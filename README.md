# Kingdom Hearts Re:coded for PS Vita

An experimental native PS Vita port of the European Nintendo DS release. It
recompiles the ARM9 game code from the Re:coded decompilation for Vita and
provides a compatibility layer for DS graphics, audio, input, and cartridge
access. vitaGL drives rendering on the Vita GPU. The port reads game data from
your own cartridge dump at runtime.

## Install on PS Vita

Download the VPK from the [0.7.1 release](https://github.com/ggdrn/kh-re-coded-vita/releases/tag/0.7.1).
See the [0.7.1 release notes](docs/releases/v0.7.1.md) for changes and the
[0.7.0 release notes](docs/releases/v0.7.0.md) for the Port Menu and display options.

1. On a homebrew-enabled PS Vita with VitaShell, set up the shader compiler
   (`libshacccg.suprx`). Follow the [vitaGL setup instructions](https://github.com/Rinnegatamante/vitaGL#prerequisites).
2. Copy `recoded_v<version>.vpk` to the Vita over USB or FTP. Open the file in
   VitaShell to install it. If you need a VPK, see [Build the VPK](#build-the-vpk).
3. Create `ux0:data/khrecoded/` and copy your own European Nintendo DS ROM dump
   into it as `coded.nds`. The cartridge code is `BK9P`, and the dump's expected
   SHA-1 is `b9d45dcd654265fc7b8ba83f1bb3c15f011d6acf`.
4. Launch **Kingdom Hearts RE:CODED - VITA REMIX** from the LiveArea bubble. Press
   **L + R + Select** to open the Port Menu.

With the default controls, use the left stick to move and the right stick to
turn the camera. Tap **R** to lock onto or release a target. Flick the right
stick left or right while locked on to switch targets. You can change
**Lock-on controls** and **Button icons** under **Gameplay** in the Port Menu.
Restart the game after changing the icon style.

## Avatar Tag Mode

Install version 0.7.1 or later on both Vitas, connect them to the same local
Wi-Fi network, and start **Tag Mode** from **Avatar Menu**. Keep Tag Mode open
on both systems until the cards appear, then confirm in the game to keep them.
The network must allow traffic between consoles, including UDP broadcasts on
port 32770. Internet access and a PSN account are optional.

## Build the VPK

Install Python 3, Ninja, and VitaSDK with `VITASDK` set. The build links
vitaGL, vitaShaRK, SceShaccCgExt, mathneon, kubridge, and taiHEN.

From this repository, place your `coded.nds` one directory above it and run:

```sh
git clone https://github.com/kh-recoded-decomp/kh-recoded-decomp.git ../kh-recoded-decomp
python3 tools/setup_decomp.py
python3 tools/build_vpk.py --full --no-bump
```

The setup script prepares the decompilation revision pinned in `DECOMP_COMMIT`.
Find the VPK in `build/VPK/`. See the [native integration notes](docs/NATIVE_INTEGRATION.md)
and [third-party notices](THIRD_PARTY_NOTICES.md) for more detail.

## Credits

- **galetote** — PS Vita port.
- [@Rinnegatamante](https://github.com/Rinnegatamante) — vitaGL.
- [@vitasdk](https://github.com/vitasdk) and contributors — VitaSDK.
- [@Yokimitsuro](https://github.com/Yokimitsuro) and
  [@ricky074game](https://github.com/ricky074game) — Re:coded decompilation.
