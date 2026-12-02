# Xbox (a modified xemu)

This is [xemu](https://xemu.app), the original Xbox emulator, version 0.8.139
(upstream commit aa54c34), with a home screen added. Everything that makes it
an emulator is xemu's work: https://github.com/xemu-project/xemu

What is changed here (December 2026):

- **Home screen** (`ui/xui/home.cc`): shown whenever the disc drive is empty.
  Drop a disc image on the window, or click to choose one. The game is
  identified from the disc itself, its box art and disc art are fetched from
  the xemu title database and kept, and the box and disc are shown while the
  disc goes in. Recently played games are listed with their covers.
- **Disc images** (`ui/xui/disc-info.cc`): both trimmed images (XISO) and full
  disc copies are accepted; a full copy is read from where its game part
  starts, without converting the file.
- The machine is paused while the home screen is up, the window goes full
  screen when a game starts, and the drive is always empty at start-up.
- Settings live in their own folder ("Xbox"), apart from a normal xemu.
- `.github/workflows/xbox-mac.yml` builds the Mac app (Apple Silicon).

The finished Mac app is all-in-one: the Xbox boot files (BIOS) and hard disk
are inside it, so there is nothing to set up. They are added when the app is
put together on my own computer (`make-xbox-app`); this repository holds only
the program's source code, which is why they are not stored here.

Licensed like xemu: GPL version 2 (see `COPYING` and `LICENSE`).
