# MEDIA MIX

Disabled by default. Enable MEDIA MIX in the manager to let it adjust other programs' volume.

Music you play in other programs (a music player, a browser) follows the action: one volume while you
sneak, one in combat (a guard knows where you are), one once no enemies are left in the area, one in
menus. It fades between them. While your media plays, the game's own soundtrack fades out (a switch).

Each program gets its own volume back when you leave the game or switch windows; after a crash, the next
start puts it back. Voice chat, recording and audio mixer programs are ignored, and so is any program that
plays the game's own sound back. Only your own sound changes: safe in co-op, each
player can set it differently.

## Install

In [SCC Mod Manager](https://github.com/sccmods/modmanager), press **+** and pick **MEDIA MIX**.

## Notes

- [media-mix](https://github.com/sccmods/notes/blob/main/media-mix.md)

## Build

Clone [sccmods/modmanager](https://github.com/sccmods/modmanager), run `clone.bat` (puts this repo in
`mods\MediaMix\`), then `build.bat MediaMix`. Needs Visual Studio 2022+ with the x86 C++ tools.

Tests (x86 prompt, in a scratch folder):

- `tests\sessions.cpp`: lists the audio sessions the mod sees; changes nothing.
  `cl /nologo /EHsc sessions.cpp ole32.lib`
- `tests\worker.cpp`: the volume worker against a quiet tone of its own (no other program is touched).
  `cl /nologo /EHsc /std:c++17 /D_CRT_SECURE_NO_WARNINGS /I<modmanager>\common worker.cpp ole32.lib winmm.lib user32.lib`
