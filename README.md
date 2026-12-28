<div align="center">
  <img src="Assets/Square150x150Logo.scale-400.png" alt="Lumina" width="120">

  # Lumina

  **Fast, modern photo viewer for Windows**

  [![Latest Release](https://img.shields.io/github/v/release/aykq/Lumina?label=download&color=blue)](https://github.com/aykq/Lumina/releases/latest)
  [![License: MIT](https://img.shields.io/badge/license-MIT-green)](LICENSE)
  [![Platform](https://img.shields.io/badge/Windows-10%2F11%20x64-0078D4?logo=windows&logoColor=white)](https://github.com/aykq/Lumina/releases)

  [Türkçe](README-TR.md)
</div>

---

Lumina is a native Windows photo viewer built with C++23, Win32, and Direct2D. It opens in under 10 ms, renders via the GPU, and supports every major image format, including HEIC, JPEG XL, and AVIF, without requiring extra system codecs.

## Features

- **Instant startup**: <10 ms launch, no splash screen, no runtime overhead
- **GPU rendering**: Direct2D zero-copy display; zoom and pan never touch the CPU
- **Wide format support**: see table below, including animated GIF, WebP, JXL, and AVIF
- **EXIF metadata panel**: camera model, lens, shutter speed, aperture, ISO, GPS coordinates
- **OpenStreetMap preview**: inline map tile rendering for geotagged photos, click to open Google Maps
- **Prefetch cache**: ±2-photo lookahead for instant folder navigation
- **Filmstrip bar**: scrollable thumbnail strip at the bottom (toggle with **F**)
- **Photo editing**: 90° rotation, free-angle horizon correction, crop (free + fixed ratio 1:1 / 4:3 / 16:9 / …), resize
- **Full screen**: `F11` shows only the photo; the buttons and the cursor disappear while the mouse rests
- **Copy and paste**: `Ctrl+C` puts the photo on the clipboard, ready to paste into a chat or document
- **Format conversion**: the ⇄ button in the top-left toolbar or `Ctrl+Shift+S` saves a copy as JPEG, PNG, WebP, HEIC, BMP, TIFF, JPEG XL, or AVIF with per-format quality settings that are remembered and an optional size limit; EXIF and GPS data are carried over and the original stays untouched
- **Lossless JPEG ↔ JPEG XL**: repacks a JPEG as a smaller JXL without touching the image, and turns that JXL back into the original file byte for byte. Works on a single photo or on every JPEG in the folder at once; the JPEGs are kept
- **Drag and drop**: drop a photo or a folder on the window to open it, no default app change needed
- **Explorer thumbnails**: `LuminaShell.dll` adds thumbnail support for HEIC, JXL, AVIF, and WebP
- **Multi-instance**: every Explorer double-click opens an independent, isolated window

## Supported Formats

| Format | Extension(s) | Animated | EXIF / GPS |
|--------|-------------|:--------:|:----------:|
| JPEG | `.jpg` `.jpeg` | ❌ | ✅ |
| PNG | `.png` | ❌ | ✅ |
| BMP | `.bmp` | ❌ | ❌ |
| GIF | `.gif` | ✅ | ❌ |
| TIFF | `.tif` `.tiff` | ❌ | ✅ |
| ICO | `.ico` | ❌ | ❌ |
| WebP | `.webp` | ✅ | ✅ |
| HEIC / HEIF | `.heic` `.heif` | ❌ | ✅ |
| JPEG XL | `.jxl` | ✅ | ✅ |
| AVIF | `.avif` | ✅ | ✅ |

## Screenshots
![Main window with the filmstrip](Assets/screenshots/main.jpg)

![Info panel with EXIF data and a map](Assets/screenshots/info.jpg)

![Convert dialog](Assets/screenshots/convert.jpg)

## Installation

Download the latest release from **[GitHub Releases](https://github.com/aykq/Lumina/releases/latest)**.

| Package | Description |
|---------|-------------|
| `Lumina-*-x64-Setup.exe` | Recommended: guided installer (Inno Setup) |
| `Lumina-*-x64.msi` | MSI for enterprise / Group Policy deployment |
| `Lumina-*-x64-Portable.zip` | Extract the entire folder and run `Lumina.exe`. Keep `portable.flag` beside it. Preferences and location cache stay in `data/` |

**System requirements:** Windows 10 version 1809 (build 17763) or later, x64.

### SmartScreen notice

The installer is not Authenticode-signed. Windows Defender SmartScreen may show an *Unknown publisher* warning on first run.

1. Click **More info → Run anyway**
2. Verify integrity: `certutil -hashfile Lumina-*-Setup.exe SHA256` and compare against `SHA256SUMS.txt`
3. SLSA provenance: `gh attestation verify <artifact> --repo aykq/Lumina`

## Keyboard Shortcuts

| Key | Action |
|-----|--------|
| `←` / `→` | Previous / next photo |
| `Ctrl+←` / `Ctrl+→` | Rotate 90° CCW / CW |
| `[` / `]` | Rotate 90° CCW / CW (alternate) |
| `Delete` | Delete current photo |
| `F11` | Full screen |
| `Ctrl+O` | Open a photo |
| `Ctrl+C` | Copy the photo |
| `Ctrl+S` | Save changes |
| `Ctrl+Shift+S` | Convert format |
| `+` / `-` / `0` | Zoom in / zoom out / fit to window |
| `I` | Toggle info / metadata panel |
| `F` | Toggle filmstrip bar |
| `T` | Toggle 12 h / 24 h time format |
| `F1` | Show all shortcuts |
| `Esc` | Leave full screen, or close the window |
| `Ctrl+W` | Close window |
| Double-click | 2.5× zoom / reset to fit |
| Scroll wheel | Zoom in / out (15% steps) |
| Drag | Pan |

## Building from Source

**Prerequisites**

- [Visual Studio 2022](https://visualstudio.microsoft.com/) with the **Desktop development with C++** workload
- Windows 10 SDK ≥ 10.0.19041
- [vcpkg](https://github.com/microsoft/vcpkg) (any recent version; dependencies are declared in `vcpkg.json`)

```powershell
# Clone the repository
git clone https://github.com/aykq/Lumina.git
cd Lumina

# Integrate vcpkg with MSBuild (once per machine)
vcpkg integrate install

# Build: vcpkg.json pulls all dependencies automatically on first build
msbuild LuminaCpp\LuminaCpp.vcxproj /p:Configuration=Release /p:Platform=x64 /m
msbuild LuminaShell\LuminaShell.vcxproj /p:Configuration=Release /p:Platform=x64 /m
```

Output lands in `x64\Release\`.

**Register the shell extension (optional)**

```powershell
# Run as Administrator
regsvr32 "x64\Release\LuminaShell.dll"
# To unregister
regsvr32 /u "x64\Release\LuminaShell.dll"
```

**HEIC decoding note:** Lumina decodes 8-bit HEIC photos with the graphics card's own video decoder, no extra codec needed. Where that is not possible it uses the bundled libheif decoder or the Windows codec automatically.

## Contributing

Issues and pull requests are welcome. Please open an issue before starting a significant change so we can discuss the approach.

## Map data

Map tiles and data are © [OpenStreetMap contributors](https://www.openstreetmap.org/copyright), available under the [ODbL](https://opendatacommons.org/licenses/odbl/).

## License

MIT © 2025 AykQ. See [LICENSE](LICENSE).

Third-party libraries and their licenses are listed in [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md).
