# StartGlass

Windows 10 全屏开始屏幕背景与透明度自定义工具，单个 `StartGlass.exe`。

## 功能

- 自定义开始屏幕背景图
- 调节背景与图标之间的遮罩浓度
- 调节磁贴、分组/文件夹底板不透明度
- 左侧侧边栏始终透明
- 图形界面默认英文，可切换中文
- 命令行参数与开机自动应用（可选）

## 用法

直接运行 `StartGlass.exe`，选择背景图、拖动滑块，点击 **Apply & Inject**，然后按 Win 键查看效果。

命令行示例：

```
StartGlass.exe --image "D:\Pics\bg.jpg" --overlay 0 --tile 50 --group 50
```

参数：`--image`、`--overlay`、`--tile`、`--group`、`--auto` / `--no-auto`、`--lang en|zh`、`--gui`。

## 原理

`StartGlass.exe` 内嵌 `StartGlassTap.dll`，通过 `InitializeXamlDiagnosticsEx` 注入
`StartMenuExperienceHost.exe`，调整全屏开始屏幕的可视化树元素。

配置保存在 `HKCU\Software\StartGlass`。由于开始菜单宿主运行在 AppContainer 中，加载器会把数值参数
写入宿主包临时目录的 `startglass-config.dat`，DLL 从该文件读取。

## 构建

GitHub Actions（`.github/workflows/build.yml`）在 `windows-latest` 上编译 DLL 并嵌入 exe。

## 许可

MIT License（独立实现，不包含 TranslucentSM 源码）。
