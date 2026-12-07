# MD_EMU

MD_EMU is a ready-to-run Sega Mega Drive (a.k.a. Sega Genesis) emulator. It
bundles the ClownMDEmu emulation core with its own SDL2 desktop frontend, so you
can build it and play straight away. It is based on ClownMDEmu by Clownacy.
The frontend, updates and optimisation are by Darragh O'Connor.

- `source/` and `libraries/`: the ClownMDEmu emulation core (by Clownacy).
- `frontend/main.c`: the MD_EMU frontend (video, audio, input, welcome screen
  and ROM browser).

![MD_EMU welcome screen](docs/screenshots/welcome-screen.png)

Start MD_EMU with no arguments and it opens on the welcome screen, which waits
for a ROM. Add games by dropping them on the window; they are saved to your
`ROMS/` library, where you can browse them, see their info and box art, and pick
one to play.

![MD_EMU game library](docs/screenshots/game-library.png)

## Quick start

```sh
brew install sdl2 sdl2_image pkg-config   # one-off, macOS
cd MD_EMU
git submodule update --init    # one-off, if the libraries/ folders are empty
make                           # builds ./md_emu
./md_emu                       # opens the welcome screen
```

Then load a game you own:

1. Copy your ROM into the `ROMS/` folder, or drag it onto the window, or press
   `O` to browse for it.
2. Select it with Up/Down and press Enter.
3. Play (see [Controls](#controls)). Press Esc to pause and return to the menu.

## Building

Requirements: a C compiler, `make`, `pkg-config`, SDL2 and SDL2_image
(on macOS: `brew install sdl2 sdl2_image pkg-config`), plus `curl` for box art
downloads (already on macOS).

Make sure the submodules are present, then build:

```sh
cd MD_EMU
git submodule update --init
make
```

This produces the `md_emu` executable.

## Running

```sh
./md_emu                    # welcome screen / ROM browser
./md_emu ROMS/game.bin      # load a ROM directly, skipping the menu
```

You supply your own ROMs. None are included.

## Your game library

The `ROMS/` folder is your library. It is created next to the executable and
updated automatically:

- **Add games:** drop one or more ROM files (`.bin`, `.md`, `.gen`) onto the
  window, or press `O` to pick a file (macOS). Each ROM is copied into `ROMS/`.
  Dropping a single ROM starts it straight away; dropping several adds them all
  and leaves you at the menu. You can also copy files into `ROMS/` yourself, and
  they appear the next time the menu is shown.
- **Browse and select:** Up/Down (or PgUp/PgDn) to move through the list, Enter to
  play. `Esc` pauses a running game and returns to the menu.
- **Game info:** shown for the selected game and read from the ROM's own header:
  title, year, publisher code, serial number, region(s) and size. ROMs without a
  standard header just show their file name.
- **Box art:** the first time a game is added, MD_EMU downloads its box art in the
  background and caches it in `ROMS/art/`. Art is matched by file name, so it works
  best with No-Intro style names such as `Sonic The Hedgehog (USA, Europe).bin`.
  If no art exists, a cartridge is drawn from the ROM's title and region instead.
  A "not found" result is remembered, so each game is only looked up once.

Battery saves (SRAM) are stored next to the ROM as `<rom>.sav`.

### Privacy and offline use

The only thing sent over the network is the game's file name (as part of a
request to `raw.githubusercontent.com`, which hosts the public
[libretro-thumbnails](https://github.com/libretro-thumbnails) art). ROM contents
are never uploaded. To turn all network access off:

```sh
MD_EMU_OFFLINE=1 ./md_emu
```

To use a different library folder, set `MD_EMU_ROMS=/path/to/folder`.

## Limitations

- Cartridge ROMs only (`.bin`, `.md`, `.gen`, up to 8 MB). Mega CD and CD audio
  are not supported by this frontend. Interleaved `.smd` dumps are not supported.
- Some Mega Drive features are not yet emulated by the core; see `TODO.md`.
- Single player (player 1 keyboard controls only).
- Box art needs a network connection and a file name that matches the libretro
  naming; games without a match get the generated cartridge.

## Controls

| Action | Key |
|---|---|
| D-pad | Arrow keys |
| A / B / C | Z / X / C |
| X / Y / Z | A / S / D |
| Start | Enter |
| Mode | Right Shift |
| Soft reset | R |
| Pause and return to the menu | Esc |
| Resume a paused game (from the menu) | Esc |
| Quit (from the menu) | Q |

## Credits

- ClownMDEmu emulation core by Clownacy:
  https://github.com/Clownacy/clownmdemu-core
- MD_EMU frontend, updates and optimisation by Darragh O'Connor.

The sections below are the original ClownMDEmu core documentation, kept for
reference. Where they talk about the core being separate from a frontend, MD_EMU
supplies that frontend itself.


# Overview

ClownMDEmu is a Sega Mega Drive (a.k.a. Sega Genesis) emulator.

Some standard features of the Mega Drive are currently unemulated (see
`TODO.md` for more information).

This repository contains ClownMDEmu's emulation core, which is intended to be
self-contained and highly-portable, along with the MD_EMU frontend described
above.


# Design

The emulation core's code (`source/`) adheres to the following principles,
emphasising minimalism and portability. These rules apply to the core only; the
MD_EMU frontend is ordinary SDL2 code and does not follow them (for example, it
uses dynamic memory and floating-point audio resampling).

- Use C89. This is required in order to support as many compilers as possible.
  Ideally, the code should be valid C++ as well, in order to support both C and
  C++ compilers.

- Use integer-only logic. The Sega Mega Drive/Sega Genesis had no support for
  floating point types. Therefore, emulating it should not require floating
  point types. Additionally, floating point types are prone to rounding error
  and other precision issues, so I do not trust them. I am also concerned about
  their performance compared to integers, especially on lower-end hardware.

  - There is one exception to this rule: functions relating to generating
    'constant' data. The reasoning for this is that platforms with poor
    floating-point support can have this data be computed at build-time and
    embedded into the executable.

- Do not use dynamic memory. Memory allocation is slow, will cause memory leaks
  when not correctly freed, and can cause software to fail mid-execution when
  memory is exhausted, which is more effort to account for than it is worth.

- Use no global state. All state should be kept in a struct which functions
  access through a pointer, allowing for such things as simple fast save-state
  support as well as the possibility of running multiple instances of the
  emulator at once. Note that the state must not contain pointers, so that it
  is relocatable and position-independent. Likewise, the state must not depend
  on outside state, so that it is useable across multiple executions of the
  emulator.

- Operate within the guarantees of the C standard: no undefined behaviour and
  no implementation-defined behaviour.

  - Do not depend on integer type sizes. 'char', 'short', 'int', and 'long' may
    be different sizes on different platforms, so do not rely on their ability
    to hold (or not hold) values larger than their standard capacities:
    - -127 to 127 for 'signed char'.
    - 0 to 255 for 'unsigned char'.
    - -32767 to 32767 for 'short' and 'int'.
    - 0 to 65535 for 'unsigned short' and 'unsigned int'.
    - -2147483647 to 2147483647 for 'long'.
    - 0 to 4294967295 for 'unsigned long'.

  - Do not assume that 'char' is always signed by default; it is not. For
    instance, it is unsigned by default on ARM CPUs.

  - Do not rely on C language extensions.

  - Do not rely on endianness. Code should work correctly on both little-endian
    and big-endian CPUs.

  - Do not rely on signed number representation. That is to say, do not assume
    that negative numbers are represented in binary as two's complement.

- Use original code. No emulation components should be taken from other
  emulators or libraries. For example, rather than use something like
  [Musashi](https://github.com/kstenerud/Musashi), the 68000 emulation core is
  custom. Likewise, a custom YM2612 emulation core is used instead of
  [Nuked-OPN2](https://github.com/nukeykt/Nuked-OPN2).

The emulation core is implemented as a library, with all platform-specific logic
being relegated to a separate frontend program.

ClownMDEmu attempts to balance correctness with performance, acting as a more
high-level emulator than accuracy-focussed alternatives may.

The core exposes a relatively low-level interface: audio from the FM and PSG
are output separately at their native sample rates, and video is output a
single scanline at a time in its native indexed format. This is to give the
frontend the most flexibility in how it can process the data for delivery to
the user. For instance, if the platform can play multiple separate audio
streams at once, then the frontend can skip the expensive steps of audio
resampling and mixing.


# Compiling

To build MD_EMU, use the `Makefile` (see "Building" at the top of this file).

The core on its own can also be built as a static library using CMake, however it
should not be hard to make it use a different build system if necessary as its
build process is not complicated. CMake does not build the MD_EMU frontend.

Be aware that this repo uses Git submodules; use `git submodule update --init`
to pull in these submodules before compiling.


# Licence

ClownMDEmu is free software, licensed under the AGPLv3 (or any later version).
MD_EMU is built on it and is covered by the same licence. See `LICENCE.txt` for
more information.
