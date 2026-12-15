<p align="center"><img src="assets/beforeandafter.png" alt="Before and after"></p>

# StartGlass

A single-file Windows 10 tool to customize the fullscreen Start screen background and transparency.

## Features

- Custom background image
- Adjustable overlay between background and icons
- Adjustable tile and group plate opacity
- Transparent left sidebar
- English GUI (switchable to Chinese)
- CLI options and optional auto-apply
- Reset to default Start screen

## Usage

Run `StartGlass.exe`, choose an image, adjust the sliders, click **Apply & Inject**, then press the Win key.

CLI example:

```
StartGlass.exe --image "D:\Pics\bg.jpg" --overlay 0 --tile 50 --group 50
```

Options: `--image`, `--overlay`, `--tile`, `--group`, `--auto` / `--no-auto`, `--reset`, `--lang en|zh`, `--gui`.

## Build

GitHub Actions builds the DLL on `windows-latest` and embeds it into the exe.

## License

MIT License.
