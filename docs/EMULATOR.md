# Running the app without a reader: emulators

Surveyed on 2026-12-29 from the projects' own documentation. **Nothing here has
been run by us yet**: whether this app starts in any of them is an open
question. Once somebody tries, replace this line with the result.

## The one to try first: eink-emulator

[katadelos/eink-emulator](https://github.com/katadelos/eink-emulator) boots the
stock firmware in QEMU: the original kernel, root filesystem and applications.
Why it fits:

- It has a PB629 (Verse) profile:
  [its page](https://github.com/katadelos/eink-emulator/blob/main/docs/pocketbook-629.md).
  The PB634 (Verse Pro) is there too. PocketBook support is marked experimental.
- It is documented for macOS and opens a native window. QEMU is built from
  source on first use.
- The firmware it asks for, 6.11.2020 (Qt 6.10.3), is one this app is known to
  run on. The real Qt, `com.pocketbook.controls` and library database should
  therefore be there, which no desktop simulator offers.

### Setup on a Mac

`pkgconf`, `glib`, `pixman` and `ninja` are QEMU build dependencies; the list
may be incomplete. Clone it outside this repository.

```sh
brew install e2fsprogs ninja pkgconf glib pixman
git clone https://github.com/katadelos/eink-emulator.git
cd eink-emulator
curl -LO https://download.pocketbook-int.com/fw/Liangyan/629/user/20260902/sw_20260902_U629_6.11.2020_user.zip   # 418 MB
./eink import sw_20260902_U629_6.11.2020_user.zip --model pocketbook-629
./eink create pb629 --model pocketbook-629
./eink run pb629
```

Go through the setup wizard and press Skip on the account screens. The terminal
that ran `./eink run` is the serial console, with a root shell on the guest.

### Getting the app in

There is no USB transfer and no SSH on PocketBook images. Use the network:

1. In the guest, join the open Wi-Fi network `PocketBook-QEMU`.
2. On the Mac, in this repository, after `make qt` (or with the `.app` from a
   release zip put into `build-qt/`):

   ```sh
   python3 -m http.server 8765 --bind 127.0.0.1 --directory build-qt
   ```

3. In the serial console (`10.0.2.2` is the Mac as the guest sees it):

   ```sh
   wget -O /mnt/ext1/applications/PocketBookStatistics.app http://10.0.2.2:8765/PocketBookStatistics.app
   ```

4. Restart the emulator if the app is not listed under Applications.

The app's log is `/mnt/ext1/system/pocketbook-statistics/app.log`.

**Screenshot:** in the serial console press `Ctrl+A`, then `c`, and type
`screendump /tmp/eink-screen.png -f png`. `Ctrl+A`, `c` goes back.

### What it cannot prove

- **Sleep.** Automatic suspend is disabled and standby is not modelled, so
  `note_sleep()` and the daemon's behaviour across a suspend need a reader.
- **The power button, the cover sensor and USB** are not implemented.
- **E-ink flashing and ghosting** are not modelled, according to pb629-dev.
- **Speed.** Do not measure startup time in it.

[iliasgws/pb629-dev](https://github.com/iliasgws/pb629-dev) is a set of scripts
on top of it for the same model (install over HTTP or serial, SD card image,
troubleshooting). Written for Linux, but useful as a reference.

## The others

| Project | What it is | Why not first |
|---|---|---|
| [cooperaj/pocketbook-kit](https://github.com/cooperaj/pocketbook-kit) | The emulator from the official SDK: a desktop build of the app against the SDK's own Qt 6 and InkView, in a container | Asks for Linux with X11; needs a separate qmake build of our app; not the real firmware |
| [datyoma/pbemu](https://codeberg.org/datyoma/pbemu) | Firmware 6.1-6.11 processes under `qemu-arm` in a container | Asks for Linux with Wayland |
| [42lizard/pocketbook](https://github.com/42lizard/pocketbook) | Qt 6 simulator shown in the browser, built on the same SDK as ours; its Docker image supports Apple Silicon | The controls are imitations, as in our own `test/qml/stubs/` |

## Next step

Run the released build in eink-emulator and check that it opens, shows a book
after one has been read, and matches a real PB629 screenshot in size. If it
does, relax "Appearance can be verified only on a reader" in `CLAUDE.md`.
