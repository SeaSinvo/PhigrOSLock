# PhigrOSLock

> 基于 Phigros 视觉风格的 Windows 自定义登录界面
> 作者：b 站 SeaSinvo

PhigrOSLock 是一个非官方粉丝项目，使用AI工具尝试将 Phigros 第九章风格的界面复原为可交互的 HTML 页面，并通过 Windows 凭据提供程序与 CEF 全屏宿主接管 Windows 10 / Windows 11 的登录画面。

> **实现方式说明：**
> 本项目不修改 Windows 原生登录界面的文件或界面内容，也不替换系统自带的 LogonUI；自定义界面以独立全屏置顶窗口的形式覆盖在原生登录界面之上。登录验证仍由 Windows 原生凭据流程完成。
> 本项目与 Phigros 官方及南京鸽游网络有限公司无关。游戏图片、字体及相关素材资源的版权归南京鸽游网络有限公司所有，请勿用于商业用途。

> **系统兼容性说明（v39_beta）：** 已在 Windows 10 和 Windows 11 上完成密码登录测试；Windows 11 的本地账户与微软账户（MSA）密码登录已支持（微软账户通过对应的本地 SAM 账户离线预校验后完成登录）。PIN 登录为实验性功能（`config.ini` 中 `login.pinMode=on` 开启，默认关闭），遇到系统 PIN 锁定可按 Esc 退回原生登录界面解锁；其他 Windows 版本尚未验证，请谨慎使用。

> **运行库说明：** 安装包已内置 `vcruntime140.dll`、`vcruntime140_1.dll`、`msvcp140.dll`（VC++ 2015–2022 x64 运行库），随 `cef` 目录应用本地部署，新系统无需额外安装 VC++ 运行库。

> **安全更新说明（v39_beta）：** v39 以前的版本（v38 及更早）存在凭据明文写入 `C:\ProgramData\PhigrOSCP\cef.log` 的问题（CEF 的 `CONSOLE` 日志未经过宿主脱敏）；v39_beta 在发布前已修复为禁用 CEF 文件日志（`LOGSEVERITY_DISABLE`、空 `log_file`），不再把新的密码 / PIN 写入 `cef.log`。旧版本遗留的 `cef.log` 不做强制删除，由 `debug.logKeepDays`（默认 7 天）自动清理。若曾在共享电脑上使用过旧版本，建议升级后手动删除该文件，并修改 PIN / 密码。

## 安装与卸载



1. 下载 Release 中的安装包并解压。

2. 双击 `install.bat`，按提示允许管理员权限。

3. 安装位置就是 `install.bat` 所在的目录；安装完成后不要移动或删除该目录。

4. 双击同目录下的 `uninstall.bat` 即可卸载。

`install.bat` 主要会完成以下操作：



* 关闭旧版本相关进程；

* 检查同目录下的程序文件（`cef\`、`merged_ui\`、`cp_probe\`）是否完整；

* 注册 Windows 凭据提供程序；

* 关闭 Windows 原生锁屏；

* 创建并启动登录保护服务，避免开机时露出原生登录界面；

* 检查安装是否完整。

`uninstall.bat` 会停止相关服务、移除凭据提供程序与保护服务、恢复 Windows 默认锁屏 / 登录设置，并清理 `C:\ProgramData\PhigrOSCP` 下的运行日志与缓存；不会删除安装目录里的程序文件，如需彻底清理请手动删除整个文件夹。

如果自定义界面无法使用，可以点击界面左上角的返回按钮，或按 `Esc` / `F12` / `Alt+F4` 退回原生登录界面。`v39_beta` 起 PIN 登录作为实验功能受支持（`login.pinMode=on`）；若在 PIN 模式下连续输错被系统暂时锁定，请按 `Esc` 退回原生登录界面解锁。

## 配置文件

配置文件固定为**安装根目录下的 `config.ini`**，也就是与 `install.bat`、`uninstall.bat` 同目录的文件；它不会被复制到其他位置，修改后下次锁屏 / 登录触发即生效，无需重装或重启服务。日志、缓存等运行数据仍放在 `C:\ProgramData\PhigrOSCP`。

可配置项包括：

* 启动与接管：`ui.enabled`、`ui.openMode`、`cover.enabled`、`cover.timeoutMs`
* 登录与头像：`login.allowedUsers`、`login.defaultUser`、`login.avatarSource`、`login.avatarPath`、`login.hidePassword`（输入密码时是否用 `*` 隐藏，默认 `true`，设为 `false` 显示明文）
* PIN 实验模式：`login.pinMode`（`off` 默认使用原密码校验；`on` 把输入交给后台原生 LogonUI 模拟键入 PIN）、`login.pinWrongTimeoutMs`（失败/成功通知缺失时的兜底等待，默认 10000）
* 鼠标视差：`ui.parallax.enabled`、`ui.parallax.mapDepth`、`ui.parallax.password.bg / grid / title / side`
* 音频：`audio.enabled`、`audio.bgmEnabled`、`audio.bgmVolume`、`audio.sfxVolume`、`audio.passwordLowpassHz`
* 性能与日志：`performance.fps`（默认 30，支持自定义正整数）、`debug.logLevel`、`debug.logKeepDays`

配置模板和完整注释见仓库 `installer/config.ini`。配置文件权限与其他安装文件相同，所有用户均可修改；如果配置文件不存在或某项值非法，会自动使用默认值。

## 工作原理

项目由四个部分组成：



* **凭据提供程序（Credential Provider）**：由 LogonUI 加载，负责在 Windows 登录流程中启动自定义界面、转发密码输入、接收校验结果，并在展示期间覆盖原生界面；PIN 实验模式下由它把页面输入模拟键入到后台原生 LogonUI 的 PIN 输入框，并通过安全日志 4624/4625 判断成功或失败。

* **CEF 宿主（phigr\_ui.exe）**：全屏无边框窗口，通过 Chromium Embedded Framework 加载 `merged_ui/index.html`，并与凭据提供程序通过命名管道通信。

* **登录界面页面（merged\_ui）**：负责地图主界面、密码输入页与 SaturnOS 开屏动画的全部绘制和交互。

* **黑幕守护（phigr\_guard.exe/phigr\_cover.exe）**：在开机或锁屏阶段、自定义页面尚未显示时遮挡 Windows 原生界面；宿主窗口可见后自动撤下，不干扰 Ctrl+Alt+Del 与 UAC 界面。

整体调用流程：



```
Winlogon / LogonUI
        │  加载
        ▼
PhigrOSCredentialProvider.dll
        │  启动进程内黑幕 + 拉起宿主
        ▼
phigr_ui.exe（CEF OSR 全屏宿主）
        │  加载页面并注入当前 Windows 账户头像
        ▼
merged_ui/index.html
  ├─ 地图主界面（点击六边形或按任意键进入）
  ├─ 密码输入页
  └─ SaturnOS 开屏动画
        │
        ├─ 密码正确 → 系统校验通过 → 开屏盖住欢迎界面 → 进入桌面
        └─ 返回 / Esc / F12 / Alt+F4 → 本次退回原生 LogonUI
```

密码不会保存在页面或程序中：页面只负责收集输入并交给凭据提供程序，由 Windows 原生凭据流程校验。校验失败时只触发界面错误反馈，不会进入系统的错误确认状态；校验通过后，宿主保持在最上层播放开屏动画，直到系统切换到用户桌面。对于 Windows 11 的微软账户（MSA），凭据提供程序会先找到当前账户对应的本地 SAM 账户完成离线预校验，再把登录信息交给系统完成最终验证。

## 项目结构



```
PhigrOSLock/
├─ merged_ui/                     # 登录界面页面与资源
│  ├─ index.html                  # 主页面：地图、密码页、开屏动画
│  ├─ assets/                     # 贴图、字体、音频、动画脚本、打包后的资源
│  │  ├─ resources.js
│  │  ├─ bgm_data.js
│  │  └─ ...
│  ├─ tools/
│  │  ├─ pack_assets.py           # 打包贴图/动画资源为 resources.js
│  │  └─ pack_bgm.py              # 打包背景音乐为 bgm_data.js
│  └─ README.md                   # 页面层详细说明
├─ native/
│  ├─ credential-provider/        # Windows 凭据提供程序
│  │  ├─ src/PhigrOSCredentialProvider.cpp
│  │  ├─ src/PhigrOSCredentialProvider.def
│  │  ├─ CMakeLists.txt
│  │  └─ build.bat
│  ├─ cef-host/                   # CEF OSR 全屏宿主
│  │  ├─ src/phigr_ui.cpp
│  │  ├─ src/phigr_ui.manifest
│  │  ├─ build_wrapper.bat        # 编译 libcef_dll_wrapper.lib
│  │  └─ build_phigr_ui.bat
│  ├─ guard/                      # 开机/锁屏黑幕守护服务
│  │  ├─ phigr_guard.cpp
│  │  └─ build_guard.bat
│  └─ cover/                      # 兜底遮挡窗口
│     ├─ phigr_cover.cpp
│     └─ build_cover.bat
├─ installer/                     # 安装与卸载脚本
│  ├─ install.bat
│  ├─ uninstall.bat
│  └─ 使用说明.txt
├─ .gitattributes
├─ .gitignore
├─ LICENSE
├─ THIRD_PARTY_NOTICES.md
└─ README.md
```

## 直接运行页面

页面不依赖服务器，浏览器直接打开即可预览：



```
merged_ui/index.html
```

可用参数：



* `?pw=1`：跳过点击，直接打开密码输入页；

* `?instant=1`：跳过开场动画，直接显示终帧。

页面资源和事件说明见 [merged\_ui/README.md](merged_ui/README.md)。

## 构建原生组件

### 环境要求



* Windows 10 / Windows 11 x64

* Visual Studio 2022 Build Tools（安装 “使用 C++ 的桌面开发” 工作负载）

* CEF 二进制发行版：`cef_binary_160.1.0+g2ac1e63+chromium-160.0.8195.19_windows64_beta`


  * 由于 CEF 体积较大，本仓库不包含该二进制包，请自行下载对应版本。

### 环境变量



* `VS_VCVARS`（可选）：指向 `vcvars64.bat`。未设置时会尝试 `D:\VSBuildTools\...`，也可以直接在 “x64 Native Tools Command Prompt” 中运行脚本。

* `CEF_ROOT`（编译 CEF 宿主时必需）：指向 CEF 二进制发行版根目录，该目录下应包含 `include\cef_app.h`、`Release\libcef.lib` 和 `libcef_dll\`。

### 编译

在仓库根目录执行：



```
call native\cef-host\build_wrapper.bat
call native\cef-host\build_phigr_ui.bat
call native\credential-provider\build.bat
call native\guard\build_guard.bat
call native\cover\build_cover.bat
```

产物位置：



| 组件     | 产物                                                               |
| ------ | ---------------------------------------------------------------- |
| 凭据提供程序 | `native\credential-provider\build\PhigrOSCredentialProvider.dll` |
| CEF 宿主 | `native\cef-host\src\build\phigr_ui.exe`                         |
| 黑幕守护服务 | `native\guard\build\phigr_guard.exe`                             |
| 兜底遮挡窗口 | `native\cover\build\phigr_cover.exe`                             |

安装包不再使用 `payload\`：把 `installer\` 里的 `install.bat`、`uninstall.bat`、`config.ini`、`使用说明.txt` 和下面这些程序文件夹直接放在同一级目录即可，`install.bat`/`uninstall.bat` 只读写注册表、服务和登录设置，不复制也不删除程序文件（卸载会额外清理 `C:\ProgramData\PhigrOSCP` 的日志与缓存）：

```
PhigrOSLock_Install/
├─ install.bat / uninstall.bat / config.ini / 使用说明.txt
├─ cef/                         # phigr_ui.exe、phigr_guard.exe、phigr_cover.exe、CEF 运行时
│                               # 以及 vcruntime140.dll / vcruntime140_1.dll / msvcp140.dll
├─ cp_probe/                    # PhigrOSCredentialProvider.dll、probe.on
└─ merged_ui/                   # index.html 与 assets/
```

`install.bat` 以自身所在目录为安装根 `InstallDir` 写入注册表，并据此注册凭据提供程序、服务路径和 `config.ini` 读取位置；`uninstall.bat` 只移除注册表项、服务和登录保护设置，并清理 `C:\ProgramData\PhigrOSCP`，程序文件保留，需彻底清理时手动删除整个文件夹。

### 重新打包页面资源

修改 `merged_ui\assets` 中的贴图或音频后，可执行：



```
cd merged_ui
python tools\pack_assets.py
python tools\pack_bgm.py
```

> 页面通过
> `file://`
> 直接打开，WebGL 贴图（WebP）与背景音乐（Ogg Opus）已打包为 data URI 形式，因此不依赖本地服务器。

## 适配与二次开发



* 页面逻辑集中在 `merged_ui/index.html` 与 `merged_ui/assets/anim_*.js`；

* 背景图、六边形头像、字体和音效均位于 `merged_ui/assets/`；

* 原生宿主与凭据提供程序之间通过命名管道通信；

* 详细的页面事件与结构说明见 [merged\_ui/README.md](merged_ui/README.md)。

## 第三方资源与许可

本项目**源代码**基于 MIT License 开源，详见 [LICENSE](LICENSE)。

但以下内容**不属于 MIT 许可范围**：



* `merged_ui/assets/` 中的 Phigros 游戏图片、字体及相关素材资源，版权归南京鸽游网络有限公司所有；

* 其他图标及第三方组件遵循各自原始许可；

* 游戏名称、角色、视觉设定等相关权利归南京鸽游网络有限公司所有。

本项目为非官方粉丝项目，仅用于个人学习、研究与界面复原展示，不得用于商业用途。第三方资源的详细说明与许可见 [THIRD\_PARTY\_NOTICES.md](THIRD_PARTY_NOTICES.md)。

## 致谢



* 南京鸽游网络有限公司：Phigros 原作及视觉设定；

* Chromium Embedded Framework（CEF）：全屏网页宿主能力；

* 所有开源工具的作者。

## AI 使用声明

本项目在开发、代码编写、界面复原、文档整理与安装脚本编写过程中使用了 AI 工具辅助制作，包括：



* 豆包工作

* DeepSeek V4.1 Flash

AI 辅助生成的内容已由项目作者整理、修改和测试，项目的最终发布由作者负责。

## 声明



* 本项目不是 Phigros 官方项目，也未获得官方认可或授权；

* 修改 Windows 登录界面存在一定系统风险，请自行评估；

* 使用本项目即表示你了解并自行承担相关风险。