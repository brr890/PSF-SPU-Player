# PSF SPU Player Ver 1.66

This repository contains the source required to build PSF SPU Player Ver 1.66.
The Windows player and Japanese/English usage instructions are available in the
release ZIP. Production source is in `source/` and third-party licenses are in
`licenses/`.

Included:

- Windows player UI and resources
- Track Scan for supported PS1 sequence drivers
- PSF/miniPSF/PSF2/miniPSF2, SPU, XA/STR, VAG, and ADS/SS2 playback integration
- SPU/SPU2 state and logging code used by the player
- Required public headers
- Required Audacious PSF, Audio Overload, PeOPS, and PeOPS2 source
- Build configuration and license documents

Not included:

- Test songs or BIOS files
- Diagnostic analysis scripts
- Demo programs
- Test probes and mock providers
- Test-only command-line tools
- Generated build files, logs, settings, or debug output

## Build

Install CMake, MSYS2 MinGW32, Ninja, GCC, zlib, and libarchive. Then run:

```powershell
powershell -ExecutionPolicy Bypass -File .\source\build.ps1
```

Output:

```text
source\build\mingw32-release\psf_spu_player.exe
```

The resulting 32-bit executable runs on Windows 10 32-bit and through WOW64 on
Windows 10 64-bit. GCC runtime code, zlib, and the logger are statically linked.
When the MinGW32 libarchive runtime is installed, the build also creates an
`archive` folder beside the executable. Keep it there to open ZIP, 7Z, RAR,
LHA, and LZH archives without requiring a separate 7-Zip installation.

See `LICENSE`, `THIRD_PARTY_NOTICES.md`, and `licenses/` for license terms.

## Track Scan

Use Settings > Track Scan to solo PS1 sequence tracks rather than hardware
voices. Supported drivers include AKAO, Sony SEQ/SEP, and HeartBeat SEQq.
Even with a supported driver, detection or solo playback may not work correctly
depending on the driver version and song structure.

The Tracks list supports multiple selection and temporary track names with F2.
Samples and Tracks support Shift+click range selection. Replaying the same song
preserves the solo selection; opening another song clears the selection and
temporary track names. PSF files that only replay recorded SPU writes without
the original driver or sequence do not retain original sequence-track information.

## Seeking

再生が進んだ後の戻りシークは、内部の再生状態を再構築するため、処理に時間がかかる場合があります。

Seeking backward after extended playback may take some time because the internal
playback state must be rebuilt.
