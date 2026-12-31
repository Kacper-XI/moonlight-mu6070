# Moonlight for the Samsung UN58MU6070 (2017, Tizen 3.0)

Streams games from a PC running [Sunshine](https://github.com/LizardByte/Sunshine) to the TV. The app is
`dist/Moonlight.wgt`. It should also suit other 2017 Samsung TVs (Tizen 3.0), but not 2016 or older ones.

## Set up the PC

    winget install LizardByte.Sunshine

Then open https://localhost:47990 and choose a user name and password. The browser warns about the certificate, which
is normal for Sunshine.

## Install on the TV

Any one of these:

- **USB stick, with TizenBrew Installer on the TV:** copy `dist/Moonlight.wgt` to the stick, plug it into the TV, open
  TizenBrew Installer and choose Install From USB.
- **From this PC:** run `install.cmd`. It finds the TV, says what to enter there, waits, and installs. `install.cmd
  -Uninstall` removes the app. If you use TizenBrew, set the TV's Host PC IP back to `127.0.0.1` afterwards.

Don't send the file to TizenBrew Installer's network service (port 8091): version 1.1.3 crashes on Tizen 3.0 then.

## Use it

Pick the PC, enter the PIN that the TV shows at https://localhost:47990 under PIN, and pick a game.

| While streaming | Remote | Controller on the TV |
|---|---|---|
| Menu | Back | Start + Select + L1 + R1 |
| Statistics | Play/Pause | in the menu |
| Disconnect, game keeps running | Red | in the menu |
| Arrow keys, Enter | D-pad, OK | |

Controllers that are paired with the PC work as usual and need nothing here. The TV doesn't see them, so use the remote
for Moonlight's own menus.

Defaults are 1080p, 60 fps, 20 Mbps. If the picture stutters on Wi-Fi, lower the bitrate in Settings.

*Low-delay decoding* (on by default) asks the TV's decoder not to hold frames back. It turns itself off if no picture
appears. *Video path* decides how frames reach the screen. *Fast* (the default) hands them to the browser's compositor
directly, and *Standard* draws them first. With the same 1080p clip, an MU6070 showed 60 fps with Fast and about 35 with
Standard. *Direct* uses Samsung's low-latency player, which also allows 1440p and 4K, but the MU6070 doesn't offer it. If
the TV lacks one of them, Moonlight switches to another.

## Certificates

2017 TVs only accept apps below Samsung's original "Tizen Developers Root". That authority ends on 2027-01-01, and its
successor is refused with `install failed[118]`. `signing/author.*` was issued below the original one in time. Keep these
files: new ones can't be made after that date, and the TV only updates an app from the same author. Tizen's source
suggests that packages signed with them keep installing, because an expired author is checked as of the middle of its
lifetime, but nobody has been able to try that yet.

## Rebuilding

Needs Windows and Node.js 24 or newer.

    node tools/build-native.mjs      # native/ -> build/release/  (only after changes in native/)
    node tools/package.mjs           # web/ + build/ -> dist/Moonlight.wgt, signed
    node tools/verify-package.mjs dist/Moonlight.wgt

`build-native.mjs` expects this next to the project, or wherever `MOONLIGHT_TOOLCHAIN` points:

    toolchain/sdk/pepper_63          Samsung's NaCl SDK (NaCl_SDK_v63.zip)
    toolchain/py2/tools/python.exe   Python 2.7 (the "python2" NuGet package, unpacked)

## Credits and license

GPLv3, see `LICENSE`. The streaming core comes from [Moonlight](https://github.com/moonlight-stream) by way of the
moonlight-tizen-nacl ports by OneLiberty, parsawhh, stefanochio97 and brornski. `install.cmd` uses Samsung's Smart
Development Bridge, `tools/bin/sdb.exe`, which is not part of the repository. Neither are the signing keys.
