<p align="center">
  <img src="assets/icon-256.png" width="96" alt="">
</p>

<h1 align="center">Telegram Liquid Glass</h1>

<p align="center">
  Real, see-through frosted glass for <b>Telegram Desktop</b> on Windows.<br>
  Your wallpaper and windows show through the chat list, chats, bubbles and dialogs.
</p>

<p align="center">
  <a href="../../releases/latest"><b>⬇ Download the latest release</b></a>
</p>

![Telegram Liquid Glass](docs/screenshot.jpg)
<sub>Private details in the screenshot are blurred.</sub>

## Features

- **Truly transparent.** Not a fake wallpaper: whatever is behind Telegram shows through, blurred live.
- **Everything glass:** chat list, chat background, message bubbles, header, input bar, right-click and pop-up menus, tooltips, Settings and every dialog.
- **Photos, stickers, emoji, avatars and text stay fully solid and sharp.**
- **Fast.** Runs on the GPU, the same way Telegram draws itself. No lag, even at high refresh rates.
- **Adjustable:** strong blur, light blur or clear glass, plus a transparency slider. Changes apply instantly.
- **Clean.** Installs for your user only, needs no administrator rights, and uninstalls completely.

## Requirements

- Windows 11 (tested). Windows 10 version 1903 or newer should work but is untested.
- Telegram Desktop, from the [Microsoft Store](https://apps.microsoft.com/detail/9nztwsqntd0s) or [telegram.org](https://desktop.telegram.org/). **Telegram 7.5.2 and newer needs Liquid Glass 1.1.1 or newer.**
- A graphics card that Telegram can use. Most virtual machines don't have one: Telegram works there, but stays without glass.
- **Transparency effects** turned on: Windows Settings → Personalization → Colors (the setup app can turn this on for you)

Nothing else is needed: no Windhawk, no other tools.

## Install

1. Download **`TelegramLiquidGlass.exe`** from the [latest release](../../releases/latest).
2. Run it and click **Install**. When it asks, let it restart Telegram.
   - Windows may show *"Windows protected your PC"* because the app is new and not code-signed. Click **More info → Run anyway**.
3. In Telegram, open **Settings → Advanced → ANGLE graphics backend** and choose **Direct3D 11** (**Auto** also works). Telegram restarts.
4. Apply the theme: send **`LiquidGlass.tdesktop-theme`** to your **Saved Messages** in Telegram, click it, press **Apply this theme**, then **Keep changes**. (Older Telegram versions also have *Settings → Chat Settings → Choose from file*.)
   - The setup app's **Show theme file** button opens the folder that contains it. It is also attached to every release.

That's it. Telegram is glass from now on, every time you start it.

## Settings

Open **Telegram Liquid Glass** from the Start menu:

| Setting | What it does |
|---|---|
| **Background blur** | *Acrylic*: strong, smooth blur (default). *Light blur*: lighter blur. *No blur*: fully clear glass. |
| **Transparency** | 100% is the default look. Higher is more see-through (up to 200%), lower is more solid. |
| **Restart Telegram** | Quits Telegram cleanly and starts it again. |

Changes apply to the open Telegram window right away.

## Uninstall

Click **Uninstall** in the app, or remove it from **Windows Settings → Apps → Installed apps**. Telegram restarts without the glass. Afterwards pick a normal theme in Telegram (**Settings → Chat Settings**).

Everything is removed: the program folder, the startup entry, the Start menu shortcut and the Apps list entry.

## How it works

Telegram Desktop draws its whole window with Direct3D 11, and every picture it draws is solid. That is why blur tools like Mica For Everyone or Windhawk's Translucent Windows can't make Telegram see-through.

Telegram Liquid Glass loads a small engine (`TelegramLiquidGlass.dll`) into Telegram:

1. The **Liquid Glass theme** paints every surface that should become glass (chat list, chat background, bubbles, dialogs, …) in its own exact "key" color.
2. When Telegram creates its window surface, the engine steps in. Up to Telegram 7.5.1 it gives Telegram an off-screen surface instead and shows the result itself. Since 7.5.2 Telegram's own surface can hold transparency, so the glass is drawn right into it.
3. For every frame, a tiny **GPU shader** turns the key colors into see-through glass. Antialiased edges of text and icons are blended correctly, and photos and other content are left untouched. The result is shown with real transparency through DirectComposition.
4. Windows blurs whatever is behind the window and puts the glass frame on top.
5. A pixel only counts as glass when it is part of a glass area, so dark pixels in photos, stickers and avatars that happen to share a glass colour stay solid. Fades between two glass surfaces, and the soft shadows around panels, are recognised too, so dialogs and menus open without flashing solid.
6. Right-click menus and tooltips are separate windows that Telegram draws on the CPU. The engine runs the same transform on their image, and each part of the menu gets its own small rounded blur window underneath, so the blur follows the menu's shape.

A small background helper (`TelegramLiquidGlass.exe --watch`, started when you sign in) notices when Telegram starts and loads the engine before Telegram creates its window. It is tiny: about 14 MB of memory and well under 1% of one CPU core. If the helper isn't running, Telegram simply starts normally without glass; it is never blocked from opening.

The setup app checks GitHub once when you open it and shows an **Update** button when a newer release exists. The background helper never goes online.

Files live in `%LOCALAPPDATA%\Programs\TelegramLiquidGlass`: `settings.ini` holds your settings, and `setup.log` and `engine.log` help with troubleshooting.

## Troubleshooting

| Problem | Fix |
|---|---|
| Telegram looks dark but not see-through | Turn on Transparency effects (Windows Settings → Personalization → Colors). Some battery-saver modes turn it off. |
| Telegram looks normal, no glass at all | Telegram 7.5.2 and newer needs Liquid Glass **1.1.1** or newer. Then make sure the ANGLE graphics backend is **Direct3D 11** or **Auto**, not *Disabled*, and click **Restart Telegram** in the app. |
| `engine.log` says *no glass: Telegram draws its window without Direct3D 11* | Telegram isn't using the graphics card. That is normal in a virtual machine without one. On a real PC, check the ANGLE setting above, and in *Settings → Advanced → Experimental settings* keep *Use Qt RHI renderer* on and *Force ANGLE renderer* off. |
| Some areas are solid | Make sure the **Liquid Glass** theme is applied (step 4). Chats with their own custom wallpaper keep that wallpaper. |
| The app says *helper NOT running* | Click **Reinstall / Update**. If it keeps stopping, your antivirus may be blocking it: see below. |
| Antivirus warning | The app loads its engine into Telegram, which some antivirus programs flag. Everything is open source here, and you can build it yourself (see below). |

## Known limitations

- The photo/video viewer and calls are not glass.
- Telegram has to be restarted after installing or updating.
- When a dialog fades in over a photo, the photo shows through the dialog for a split second.
- **Updating from 1.0:** apply the new `LiquidGlass.tdesktop-theme` again (install step 4). Menus need the new theme to become glass.

## Build from source

You need [llvm-mingw](https://github.com/mstorsjo/llvm-mingw/releases) (any recent `ucrt-x86_64` build) and PowerShell. Node.js is needed only to regenerate the theme.

```powershell
.\build.ps1 -Toolchain C:\path\to\llvm-mingw-ucrt-x86_64          # builds dist\TelegramLiquidGlass.exe
.\build.ps1 -Toolchain C:\path\to\llvm-mingw-ucrt-x86_64 -Theme   # also regenerates the theme
```

| Path | Contents |
|---|---|
| `mod/telegram-liquid-glass.wh.cpp` | The glass engine. It is also a ready-to-use [Windhawk](https://windhawk.net) mod. |
| `src/engine/` | Builds the engine as a standalone DLL (MinHook instead of Windhawk). |
| `src/launcher/` | Setup app and background helper. |
| `theme-src/` | Theme generator, plus Telegram's official Night palette it is based on. |
| `third_party/minhook/` | [MinHook](https://github.com/TsudaKageyu/minhook) 1.3.4 (BSD-2-Clause). |

### Windhawk users

If you already use Windhawk, you can use the mod directly instead of the app: in Windhawk create a new mod, paste `mod/telegram-liquid-glass.wh.cpp`, compile and enable it. Then do install steps 3 and 4 and restart Telegram.

## License

[GPL-3.0](LICENSE). The theme is based on Telegram Desktop's Night theme (GPL-3.0). MinHook is © Tsuda Kageyu and contributors (BSD-2-Clause, see `third_party/minhook/LICENSE.txt`).

This project is not affiliated with or endorsed by Telegram.
