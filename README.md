# StartGlass

Windows 10（全屏开始屏幕）自定义背景图与透明度工具，单个 `StartGlass.exe`。

## 功能

- 自定义全屏开始屏幕背景图片（JPG / PNG / BMP / GIF，等比铺满）
- 调节背景图与图标之间的灰色遮罩浓度（0–100）
- 调节磁贴底板（`Rectangle#Background`）背景不透明度（0–100，0 = 只剩图标与文字）
- 调节分组/文件夹底板（`EdpGroupPlate`）不透明度（0–100）
- 图形界面默认英文，可通过右上角 `中文 / English` 按钮即时切换并记住选择；命令行同样默认英文（`--lang zh` 可切中文）
- 支持开机自动应用：勾选“Apply automatically at sign-in / 开机自动应用”或运行 `StartGlass.exe --auto` 后，会安装一个后台守护进程（复制到 `%LOCALAPPDATA%\StartGlass\StartGlass.exe` 并写入 `HKCU\...\Run`），登录后检测到开始菜单宿主启动即自动注入并同步配置；`--no-auto` 可关闭。
- 命令行参数

## 用法

- 双击 `StartGlass.exe`：打开配置窗口（默认英文界面，点击 `中文` 按钮切换为中文），选图、拖动滑块，点“Apply & Inject”/“应用并注入”。
- 命令行：
  ```
  StartGlass.exe --image "D:\Pics\bg.jpg" --overlay 0 --tile 60 --group 40
  StartGlass.exe --lang zh --image "D:\Pics\bg.jpg" --overlay 0
  ```
- 不带参数直接运行本程序只会走图形界面；每次重启电脑或开始菜单宿主进程重启后需重新运行一次本程序。

## 原理

`StartGlass.exe` 内嵌 `StartGlassTap.dll`（RCDATA 资源）。运行时把 DLL 与背景图缓存释放到
`%LOCALAPPDATA%\Packages\Microsoft.Windows.StartMenuExperienceHost_cw5n1h2txyewy\AC\Temp\`，
通过系统 `Windows.UI.Xaml.dll` 的 `InitializeXamlDiagnosticsEx` 接口注入到
`StartMenuExperienceHost.exe`，监听 XAML 可视化树并对以下元素做处理：

| 元素 | 作用 |
| --- | --- |
| `Border#FallbackFullBleedBackground` | 设为自定义背景图（`ImageBrush`，UniformToFill，不透明；无图时透明） |
| `Border#FullBleedBackground` | 置为透明 |
| `Border#BackgroundColorOverlay` | 元素不透明度 = `BackgroundOpacity / 100` |
| `Rectangle#Background` / `Rectangle#BackgroundElement` | 磁贴底板不透明度 = `TileOpacity / 100`（`Loaded` 后重应用并监听变更） |
| `Rectangle#EdpGroupPlate` | 分组/文件夹底板不透明度 = `GroupPlateOpacity / 100` |

## 配置注册表

`HKCU\Software\StartGlass`

| 值 | 类型 | 说明 |
| --- | --- | --- |
| `BackgroundImage` | REG_SZ | 背景图片路径（空 = 不设置图片） |
| `BackgroundOpacity` | DWORD | 0–100，遮罩浓度 |
| `TileOpacity` | DWORD | 0–100，磁贴底板不透明度（默认 100） |
| `GroupPlateOpacity` | DWORD | 0–100，分组/文件夹底板不透明度（默认 100） |
| `Language` | REG_SZ | 界面语言：`en`（默认，英文）或 `zh`（中文） |
| `AutoStart` | DWORD | 1 = 已开启开机自动应用，0 / 不存在 = 关闭 |

注意：开始菜单宿主是 AppContainer 进程，无法读取 `HKCU\Software\StartGlass`。加载器会在注入前把
`BackgroundOpacity`、`TileOpacity`、`GroupPlateOpacity` 写入宿主包临时目录的 `startglass-config.dat`，
内嵌 DLL 从该文件读取数值。

## 构建

GitHub Actions（`.github/workflows/build.yml`）在 `windows-latest` 上用 MSVC + C++/WinRT 编译
`StartGlassTap.dll`，复制到 `loader\` 后编译并嵌入 `StartGlass.exe`，产物为 artifact `StartGlass-exe`。

## 许可

本仓库为独立重写实现，不包含 TranslucentSM 源码。

本项目基于 MIT License 开源。
