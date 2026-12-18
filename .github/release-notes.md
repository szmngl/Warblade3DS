**Warblade 1.34 for the New Nintendo 3DS / New 3DS XL / New 2DS XL.** No game files are included: you need your own copy of Warblade's `data` folder.

> [!IMPORTANT]
> **Luma3DS: set "New 3DS CPU" to "Clock+L2"** (hold SELECT while powering on, change the option, press START). With it off, some setups give Warblade only the original 3DS memory and it crashes at start or shows a "needs a New 3DS" message.

### Install
1. Download **`warblade.cia`** below and install it with FBI (it comes with the usual 3ds.hacks.guide setup) (or scan the QR code in the README with FBI's *Remote Install -> Scan QR Code*). It appears on the HOME Menu.
   *Homebrew Launcher instead?* Put **`warblade.3dsx`** in `sdmc:/3ds/`.
2. Copy your game's `data` folder to `sdmc:/3ds/warblade/data/` (`warblade.pac`, `samples/`, `music/`).
3. Luma3DS setting **New 3DS CPU: Clock+L2** (see above).
4. Sound needs the DSP firmware dump: Rosalina menu (L + Down + SELECT) -> Miscellaneous options -> Dump DSP firmware.

The first start converts the pictures and sounds (a few minutes); later starts take about 15-20 seconds. Installing a newer `.cia` over an older one keeps settings and profiles.

Full instructions and controls: see the [README](https://github.com/szmngl/Warblade3DS#readme).

`debug-symbols.zip` is only for reporting crashes.
