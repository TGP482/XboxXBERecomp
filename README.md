# Xbox XBE Recomp
A tool for creating unofficial native PC ports of original Xbox games via static recompilation. The game's x86 code is translated to C++ ahead of time and built into a 64 bit Windows executable, the Xbox kernel, Direct3D and DirectSound calls are implemented on Windows, and everything is drawn with Direct3D 12, Direct3D 11 or Vulkan and played through XAudio2.

For Xbox 360 games, see [Xbox 360 XEX Recomp](https://github.com/TGP482/Xbox360XEX-Recomp).

This tool was originally created for porting [Tom Clancy's Splinter Cell: Double Agent](https://github.com/TGP482/SCDoubleAgent-XBERecomp) and was later used to port:
- [BLACK](https://github.com/TGP482/BLACK-XBERecomp)
- [007: From Russia With Love](https://github.com/TGP482/007FRWL-XBERecomp)
- [007: Nightfire](https://github.com/TGP482/007Nightfire-XBERecomp)
- [Red Dead Revolver](https://github.com/TGP482/RDR-XBERecomp)

> [!NOTE]
> This project does not include any game assets. You must provide the files from your own legally acquired copy of the game to install or build.

## Installation
This tool is for making your own port. If you just want to play one, use the links above.

- Copy the `templates/game` folder to a new repository. It has everything needed to start a port.
- Place this repository inside it as `sdk`, or beside it as `XboxXBE-Recomp`. If neither is there, it's downloaded when you build.

## Game Setup
### 1. Name Your Port
The first build reads the game's name from its `.xbe` and uses it for the exe, the window title and the release zip.

- If the game's main `.xbe` isn't `default.xbe`, set `GAME_XBE` at the top of `build.bat`.
- To change the names after the first build, edit `title_name` (window title) and `library` (exe name, written as `<exe>.dll`) in `config\game.toml` and build again.
- Fill in `src/common/game_info.cpp`, which holds the game's own settings.

### 2. Add the Required Game Files
Place your extracted game data files in the `assets` folder, with the game's `.xbe` and its folders beside it. Never upload game files, keys or generated code to your repository.

> [!NOTE]
> Building does not support the ISO format, so the files must be extracted. ISOs only work for playing.

### 3. Install Dependencies
Install [Visual Studio 2022](https://visualstudio.microsoft.com/downloads/) and select the following **Workloads** and **Individual components**:
- Desktop development with C++
- C++ Clang tools for Windows
- C++ CMake tools for Windows

> [!TIP]
> `build.bat` offers to install the Clang and CMake components for you if they're missing.

### 4. Build the Project
- Run `build.bat`. The first build recompiles the entire game and can take 30 to 90 minutes on weaker systems.
- The first build also runs `xbe_symbols`, which finds the Xbox library functions in your game and writes them to `config\game.toml`. Any it couldn't find are listed and set to 0, and the game stops with an error if it calls one. You can fill these in by hand.
- After an SDK update, `build.bat` scans the game again and adds any names it can find now. Your own changes are kept, and only a `0` marked `# not found` is filled in, so remove that comment if a name should stay at 0.
- When it finishes, run the exe in `out\build\release`.
- If the game reaches code the recompiler missed, it closes and leaves the address in `missed.txt` beside the exe. Run `build.bat` again to add it, which happens by itself if you started the game from there. The addresses are kept in `config\missed.txt`, so include it in your repository.

### 5. Change the Game's Code
Changes to the game go in `src/game`.

- Define `X86_FUNC(sub_XXXXXXXX)` to replace the function at that address, and call `__imp__sub_XXXXXXXX` to run the original.
- Add a `[[hook]]` to the config to call your own code at any instruction.
- To look through the game in Ghidra, run `python sdk/tools/symbols/xbe2pe.py config/game.toml game.exe` after a build. This makes an exe Ghidra can open, with the recompiled functions already marked.

### Games With More Than One XBE
Give each `.xbe` its own config and `add_xbe_image` line. Run `xbe_symbols` with `--name` to set the folder its generated code goes in, which is also the last value in `add_xbe_image`, and with `--library` to give its exe a name of its own.

### Supported XDK Versions
Games built with the following XDK versions are supported: 3911, 4039, 4134, 4361, 4432, 4531, 4627, 4721, 4831, 4928, 5028, 5120, 5233, 5344, 5455, 5558, 5659, 5788 and 5849.

Any other version needs its own folder in `xdk`, with a `layout.toml` and a `signatures.toml`. `xbe_symbols` still fills in most of the config, using the signatures of the other versions. The new signatures are then made from the finished config:
```
xbe_symbols --sign config/game.toml --out sdk/xdk/<version>/signatures.toml
```
Signatures only store the length and hash of each function, never any library code.

## Features
### Display
- **Monitor** - Picks the monitor the game shows on, for Fullscreen and Borderless (and where Windowed opens). Lists every connected monitor by its Windows number and desktop resolution.
- **Display Mode** - Switch between Fullscreen, Borderless and Windowed.
- **Resolution** - Lists every mode your monitor reports and defaults to your desktop resolution, replacing the original 640x480 resolution.
- **Render Resolution** - Renders the game at 20% to 200% of the output resolution, allowing supersampling or downscaling independent of the window size.
- **V-Sync** - Reduces screen tearing.
- **HDR Output** - Enables HDR10 output on displays with Windows HDR turned on, detected automatically. Highlights extend up to the display's peak brightness.
- **Max Frame Rate** - Caps the frame rate to your monitor's refresh rate or a custom value, or removes the cap entirely.
- **FPS Counter** - Displays the frame rate on screen.
- **Colour Blind Mode** - Adjusts the colours for Protanopia, Deuteranopia or Tritanopia.

### Graphics
- **Renderer** - Choose between DirectX 12, DirectX 11 and Vulkan, which can be switched while the game is running. Defaults to the best one for your PC, and falls back to another if it fails to start.
- **Multisample Antialiasing (MSAA)** - Enables 2x, 4x or 8x MSAA to smooth jagged edges while preserving a sharp image.
- **Anisotropic Filtering** - Forces the selected anisotropic filtering level on all textures.

### Textures
- **Texture Replacement** - Replaces the game's textures with the `.dds` or `.png` images in the `textures\replacement` folder beside the exe.
- **Texture Dumping** - Saves every texture the game uses into the `textures\dumps` folder beside the exe as you play.
- **Dump Format** - Choose between PNG or DDS, which keeps the original compression and mipmaps.

### Input
- **Controller** - Supports Xbox, PlayStation and Switch controllers through SDL3, with hot plugging and rumble.
- **Mouse and Keyboard** - Basic keyboard and mouse support for any game, with rebindable controls. This is meant to be used until your port has its own support. Once it does, set `.keyboard = true` in `src/common/game_info.cpp` to use that instead.
- **Input Devices** - Picks which devices each player uses, from the keyboard and mouse and the connected controllers.

### General
- **Settings Overlay** - Opened with F10, or Back and Start together on a controller, and lets you change these settings while the game is running. Your port can give it the game's own colours and add its own pages.
- **Pause On Focus Loss** - Pauses the game and its sound while the window is in the background or minimized.
- **Audio Mode** - Choose between Automatic, which follows your speakers, Mono, Stereo and 5.1 Surround.
- **ISO Support** - Plays from an ISO in the `assets` folder, or from the extracted data files.
- **System Link** - System Link can be played over LAN, or by directly connecting to a friend's IP address.

### Miscellaneous
- **Boot Splash** - Place a `splash.png` (or `.bmp`) beside the exe to display a splash screen at launch.
- **Crash Dumps** - Writes crash dumps to a `CrashDumps` folder beside the exe.
- **Frame Capture** - Press F3 to save everything the game drew in a frame, along with its textures, Direct3D calls, threads and memory. Files go in the `captures` folder, or wherever `XBE_CAPTURE_DIR` points.
- **Sound Capture** - Press F4 to start saving every DirectSound call, how each sound was played, its samples, each mix bin and the mix as `.wav` files, along with levels, threads and memory, and again to stop. Files go in the same folder. Drop the `sound.capture` it makes onto the game's exe to mix the same sound again with a newer build.
- **Debug Options** - Set `XBE_PERF` to log frame timing, or `XBE_D3D12_DEBUG` to turn on the Direct3D 12 debug layer.

### Recompiler
- **Automatic Function Search** - Finds the game's functions and switch tables for you, and adds any it missed once the game reaches them. Anything else it gets wrong can be corrected in the config with `[[function]]`, `[[switch]]` and `data_ranges`.
- **Automatic XDK Setup** - Finds the Xbox library functions in a new game and writes its config, including games built with link time code generation.
- **Full CPU Support** - Translates x87, MMX and SSE code, and C++ exceptions work as they do on the Xbox. x87 precision follows the game's own setting.
- **Replaceable Functions** - Any function in the game can be replaced or hooked without editing the generated code.
- **Faster Rebuilds** - Only files that changed are written again, so small config changes don't rebuild the whole game.

### Xbox Support
- **Kernel** - Implements the threads, files, memory, crypto and EEPROM settings that games use.
- **Direct3D 8** - Implements Direct3D 8 along with the Xbox's own additions, such as palettes, gamma ramps and push buffers. Vertex programs and pixel combiners are translated to HLSL, and drawing runs on its own thread.
- **Custom Rendering** - Your port can add its own passes, render targets and shader changes on every renderer through `gpu::RenderHooks`.
- **Custom Audio** - Your port can change the game's sound mix and replace its effects through `dsound::SetMixHook`.
- **DirectSound** - Implements DirectSound with Xbox ADPCM, streams, mix bins and the game's own reverb and effects.
- **Switching Between XBEs** - Starts the matching exe when the game loads another `.xbe`, and keeps the picture on screen while it does.

## Credits
- [XenonRecomp](https://github.com/hedge-dev/XenonRecomp) for the overridable function layout and instruction hooks this follows.
- [Zydis](https://github.com/zyantific/zydis) for decoding x86 instructions, [toml++](https://github.com/marzer/tomlplusplus) for the configs, [Dear ImGui](https://github.com/ocornut/imgui) for the settings overlay and [SDL](https://github.com/libsdl-org/SDL) for the window, input and controllers.
- [xemu](https://github.com/xemu-project/xemu) and [Cxbx-Reloaded](https://github.com/Cxbx-Reloaded/Cxbx-Reloaded) as references for the Xbox's hardware and API behaviour. This project does not use emulation or any emulator code.
