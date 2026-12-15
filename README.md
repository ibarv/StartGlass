# StartGlass

A single-file Windows 10 tool to customize the fullscreen Start screen background and transparency.

## Features

- Custom Start screen background image
- Adjustable overlay between the background and icons
- Adjustable tile and group/folder plate opacity
- Transparent left sidebar
- English GUI (switchable to Chinese)
- CLI options and optional auto-apply at sign-in

## Usage

Run `StartGlass.exe`, choose an image, adjust the sliders, click **Apply & Inject**, then press the Win key.

CLI example:

```
StartGlass.exe --image "D:\Pics\bg.jpg" --overlay 0 --tile 50 --group 50
```

Options: `--image`, `--overlay`, `--tile`, `--group`, `--auto` / `--no-auto`, `--lang en|zh`, `--gui`.

## Build

GitHub Actions (`.github/workflows/build.yml`) builds the DLL on `windows-latest` and embeds it into the exe.

## License

MIT License (independent implementation, does not include TranslucentSM source code).
