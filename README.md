# IIe060 0.4

To check the version from the Amiga Shell, run `Version IIe060 FILE` or `IIe060 --version`.

Open IIe060 from Workbench or run it with no Shell arguments to show its GadTools setup window. Select a `.hdv` or `.nib` with **Load...**, choose the video mode, audio, HUD and palette, then select **Run**. For a two-sided NIB set, use **Side B...** to add the second disk before starting. The setup window uses the system font and defaults to AGA, Paula, HUD enabled and the IIe060 palette.

Use **Project → Save Prefs** (right Amiga + S) to save the setup and selected disk paths to `IIe060.prefs` next to the executable. The setup window restores those choices the next time it opens. Direct Shell launches use their command-line options.

The setup window looks for `APPLE2E.ROM` next to the executable. Builds without embedded ROMs also use `IIe060-Video.rom` and, for NIB images, `DISK2.ROM` from the same directory. To launch directly from the Shell, pass the ROM and disk paths as shown below.

RTG via Picasso96 is the default for a direct Shell launch. Add `--aga` before the firmware path to open a native PAL 320×256 screen with four bitplanes. The Apple II image is centered, and the same palette and disk controls work in either mode.

```text
IIe060 --aga APPLE2E.ROM IIe060-Video.rom TotalReplayv6.1.hdv
```

Omit the video ROM argument when using a build with an embedded character ROM. AGA uses Mikael Kalms' public-domain `c2p1x1_4_c5_bm` converter. The CPU and FPS counters and the disk LED use hardware sprites on AGA when available. They fall back to the bitmap if the sprite channels are busy.

Use `--window` for a 320×240 window on Workbench, or `--window2x` for 640×480 with doubled pixels. These are the dimensions of the image inside the window. With the window active, hold the right mouse button to open the **Emulation** menu. **Change Side** swaps two loaded NIB sides, **Reset Apple IIe** resets the guest and **Quit** closes the emulator. The window uses the existing desktop resolution and pixel format, including indexed 8-bit and Picasso96 15-, 16-, 24- and 32-bit RGB modes.

```text
IIe060 --window2x APPLE2E.ROM IIe060-Video.rom TotalReplayv6.1.hdv
```

In indexed modes, IIe060 obtains shared pens from Workbench. F7 remaps the emulator palette to those pens, so colors depend on the pens available on the desktop.

Add `--no-hud` before the firmware path to hide the CPU and FPS counters and the disk LED. It works with every video mode, in either order with `--aga`, `--window` or `--window2x`. The Disk II side-change message still appears when swapping sides.

Add `--ahi` before the firmware path to use AHI Direct for the Apple speaker. It works with any video mode, requires `ahi.device` v4 or newer, and uses the output mode and mixing rate configured for Unit 0 in AHI Preferences. If that entry is absent, it uses AHI's Music Unit defaults. Direct Paula DMA is the default when `--ahi` is omitted.

Apple IIe Enhanced emulator for AmigaOS 3.x on a 68060. The machine has 128 KB of RAM and boots a raw ProDOS hard disk image. The Amiga frontend opens a 320×240, 8-bit Picasso96 screen with an Intuition window. The Apple speaker uses direct Paula DMA on channels reserved through audio.device.

## Running

```text
IIe060 APPLE2E.ROM IIe060-Video.rom TotalReplayv6.1.hdv
```

Provide your own Apple IIe Enhanced firmware and its 4 KB character generator ROM. The firmware loader accepts the 16 KB image or the 32 KB combined image whose second half is the Enhanced firmware. The character generator also supplies the font for the CPU and FPS display. An optional fourth argument runs a fixed number of guest frames and prints the boot diagnostics.

F7 cycles the RTG palette between IIe060 (startup default), NTSC //e, Apple IIgs and AppleWin. The three alternate RGB tables come from the [MiSTer Apple IIe core](https://github.com/MiSTer-devel/Apple-II_MiSTer/blob/master/rtl/video/vga_controller.v).

F9 resets the guest and F10 exits. A digital joystick or compatible gamepad in Amiga port 2 controls the Apple IIe paddles and buttons through lowlevel.library. The arrow keys and left and right Alt also emulate the joystick. The virtual ProDOS disk is read-only. The green LED in the top-left corner flashes on disk access.

### Disk II floppy images

Supply a 256-byte Disk II firmware ROM and a standard 232,960-byte NIB image. Add a second NIB image for a double-sided disk:

```text
IIe060 APPLE2E.ROM IIe060-Video.rom --nib DISK2.ROM sideA.nib sideB.nib
```

With embedded ROMs, omit the corresponding filename. Build with `-Disk2Rom <path-to-disk2-rom>` to embed the Disk II firmware. The Disk II controller boots side A from slot 6. The green LED flashes while the drive motor is running. Press **F8** to swap sides in the same drive, or **F9** to reset with the current side mounted. NIB images are read-only.

## Building

```powershell
./build.ps1 -ToolchainBin <path-to-amiga-gcc-bin>
```

The script uses vasm and m68k-amigaos-gcc. It selects the 68060 and soft floating point. The frontend and machine use ordinary memory and AmigaOS device calls.

For a local build with your character ROM embedded, add `-CharacterRom <path-to-video-rom>` to the build command. The resulting `IIe060-local` takes the firmware ROM and the disk image as its two required arguments:

```text
IIe060-local APPLE2E.ROM TotalReplayv6.1.hdv
```

`cpu.s` is adapted from the Atari800 m68k CPU core under GPL v2 or later. `COPYING` accompanies the source. The IIe memory, video, audio, input and ProDOS block device are implemented for this project. The display approximates composite artifact color and reduces 560-dot modes to the 280-pixel guest viewport. Timing, sound quality and compatibility across the whole game catalog still need validation.

## Hardware references

- [Apple IIe Technical Reference Manual](https://www.applelogic.org/files/AIIETECHREF3.pdf)
- [Apple IIe Reference Manual](https://applelogic.org/files/AIIEREF.pdf)
- [ProDOS 8 Technical Reference, disk driver conventions](https://prodos8.com/docs/techref/adding-routines-to-prodos/)
