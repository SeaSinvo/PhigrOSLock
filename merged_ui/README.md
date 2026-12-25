# merged_ui · 第九章背景 + 密码界面合并版

双击 `index.html` 即可通过 `file://` 直接运行（资源全部从相对路径 `assets/` 读取）。

## 结构
- **背景层**（原 `chapter9_bg`）：4× 世界画布 + 穹顶底图 + 等边三角网格 + 网格内部三角格填充呼吸 + 动态三角粒子 + 蓝幕 + 暗角 + 鼠标视差 + 中央六边形头像（默认 `user.webp` 蒙版 + `ui/collection_locked_border.webp` 镂空边框；在锁屏宿主中由宿主读取当前 Windows 账户头像并通过 `RPCN_setUserPicture()` 注入）+ `DOME Back` 按钮。
  - 页面启动后会等待头像读取完成再整体显示；如果 10 秒内仍未收到头像，则使用占位头像开始绘制。
  - 输入密码时默认用 `*` 隐藏，可通过 `config.ini` 的 `login.hidePassword=false` 切换为明文显示。
- **密码界面**（原 `password_ui`）：`assets/anim_details.js` / `anim_open.js` 驱动原版开启动画，代码几乎原样拷贝，仅做接线：
  - 点击中央六边形 → 派发 `Login` → 打开密码界面并播放启动动画（背景层仍在密码界面下方，`Back` 按钮在密码界面上方，始终可点）。
  - 循环 BGM 由背景层持有（`assets/bgm_data.js` 内嵌 `bgm_ambient_loop.ogg` 的 base64，WebAudio `AudioBufferSourceNode(loop) → BiquadFilter(lowpass) → Gain → 输出`），首屏加载完成后自动开始循环；若运行环境仍被浏览器自动播放策略挂起，则首次指针/键盘交互时自动恢复。
  - 进入密码界面时将 BGM 低通滤波到配置项 `audio.passwordLowpassHz` 指定频率（默认 520Hz）；退出（回地图）恢复 20kHz。
  - 退出时播放 `assets/Tap3.ogg`。

## 事件（window 上的 CustomEvent）
| 事件 | 触发时机 |
|---|---|
| `Login` | 地图页点击中央六边形，或按任意非修饰键 |
| `Back_To_the_Map` | 密码界面点击左上角 Back（或按 Esc）：播放 Tap3、密码页面渐隐退出、恢复音频 |
| `Back_To_the_Menu` | 普通页面点击左上角 Back：整页渐入黑屏并保持，需要刷新页面恢复；在 CEF 宿主中宿主会收到该事件并退出回 Windows 原生登录界面 |
| `warn` | 密码错误（同时保留原版红色闪烁/光学畸变/TRY AGAIN 反馈） |
| `accept` | 密码正确：密码页与背景层同步用 1 秒渐隐到全屏黑屏，淡出结束后派发 |

调试：URL 加 `?pw=1` 可跳过点击直接打开密码界面；加 `?instant=1` 跳过开场动画；加 `?lite=1` 启用低帧率优化（锁屏宿主默认使用）。

## 配置
页面优先读取宿主注入的配置（`window.PHIGR_CFG`）；使用说明中的正式配置项以 `installer/config.ini` 和根目录 [README.md](../README.md) 为准，包括启动页面 `ui.openMode`、密码隐藏 `login.hidePassword`、PIN 模式 `login.pinMode`、音频、视差与帧率等。

## 重建脚本
- `python tools/pack_assets.py`：把 `assets/` 里的 WebP 贴图（`Dome_BG.webp`、`ui/back.webp` 等）重新打包进 `assets/resources.js`（data URI，供 WebGL 使用）。
- `python tools/pack_bgm.py`：把 `assets/bgm_ambient_loop.ogg` 打包为 `assets/bgm_data.js`。
