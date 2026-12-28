# VI Radio · game plugin

**GPL-3.0-or-later** · [Full license](COPYING) · [Installation](../README.md)

Это исходники игровой части VI Radio 1.0.0. Код отдельного настольного редактора сюда не входит. В папке нет музыки или пользовательского профиля. Плагину нужен индекс из ZIP релиза.

The game plugin reads a profile written by the separate desktop editor. It maps decoded packets to stations, substitutes local audio before the game mixes it into the world and reports the current track to the radio UI. The release tag versions the whole package. Component versions in logs remain independent.

| Component | Purpose |
| --- | --- |
| vi-radio-vodka.asi | Loads components from mods/vi-radio through ViceHook |
| vi-radio-broadcast.asi · 0.8.16 | MP3 playback, scheduling, metadata, vehicle gain and radio audio in the game world |
| VI-Radio-Vehicle.asi · 0.8.19 | VISE integration for the vehicle volume row |
| radio-names.asi | Station names from the live profile |
| radio-frame.asi | Optional radio wheel frames |
| radio-logos.asi | Optional pre-encoded station artwork |

## Build on Windows x64

Use Visual Studio 2022 with the C++ desktop workload and a Windows SDK. Build a static x64 Release library of [Opus 1.5.2](https://github.com/xiph/opus/releases/tag/v1.5.2) with the dynamic MSVC runtime. In an x64 developer prompt run the following from this folder, adjusting both absolute paths.

    build.cmd C:\src\opus-1.5.2\include C:\build\opus\Release\opus.lib

The script runs the vehicle menu tests and produces six modules in **out**. Replace the corresponding files in the release tree, keeping the index in **mods/vi-radio/radio-live-index.lsix**. The index contains sorted pairs of packet fingerprints and item numbers, no audio samples. The x64 VISE headers used by the adapter and the newer vehicle component are in **sdk** and **sdk120**.

## Profile format

In **mods/vi-radio/radio-live**, a file named **profile** contains the marker VI-LIVE-1 and a generation number on separate lines. Each station uses a UTF-8 TSV file named with its internal station ID. The first line is VI-MP3-1, the second is the station name. Each following line contains duration in 48 kHz frames, artist, title and MP3 path, separated by tabs, up to 4096 rows. When updating a subset of stations, the editor stages a complete new directory and retains the previous one.

## Credits and terms

VI Radio modifications © 2026 adirectx. The plugin is free software under the GNU General Public License, version 3 or any later version. It comes without warranty, including the implied warranties of merchantability and fitness for a particular purpose. See [COPYING](COPYING). The desktop editor is a separate application. The plugin license grants no rights to game assets, music, brands, or the standalone editor.

- Adapted from [GTA6 Custom Radio](https://github.com/kunaiss/GTA-6-Custom-Radio-Station) by kunaiss and contributors, including the game audio, radio wheel and track handling work. Credits to gcardoso93, Switchbladd, JaredWogan and Mbappinho. Original radio concept and player design from [GTA6-FM](https://github.com/mastersword64/GTA6-FM) by mastersword64. VI Radio adds multiple mapped stations, external profiles, timing and selection logic, extra world routing, metadata and vehicle controls.
- Vehicle UI adapted from [VolumeTiers](https://github.com/realdegrees/VolumeTiers) by realdegrees, commit 5c7c507. The original component retains its [MIT license](VolumeTiers-LICENSE.txt).
- [VISE](https://github.com/letilav0/VISE) by letilav0, [MIT](sdk/LICENSE). The generated headers retain their upstream catalog credits.
- [Opus](https://opus-codec.org/) by Xiph.Org and contributors, [BSD license](Opus-LICENSE.txt). [dr_mp3](https://github.com/mackron/dr_libs) by David Reid, license in [dr_mp3.h](dr_mp3.h).
