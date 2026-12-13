DriveClub Recomp for macOS (Apple silicon, experimental)

You need your own copy of the game: the version 1.28 update folder (it contains eboot.bin) and the base game
folder (it contains game000.dat). No game files are included. Nothing of yours is modified or copied.

Install
1. Drag DriveClub onto Applications.
2. The app is not notarized by Apple, so macOS blocks it the first time: double click it, press Done, then
   System Settings > Privacy & Security > Open Anyway.
3. Apple silicon Macs need Rosetta 2. If it is missing, in Terminal:
       softwareupdate --install-rosetta --agree-to-license

Play
- Open DriveClub, choose the two game folders in the launcher and press Play. The first start prepares the game
  files and takes a few minutes.
- Saves, settings and logs are in ~/Library/Application Support/driveclub-recomp (logs/last-run.log).
- Keep the game folders on the internal disk if you can: reading from an exFAT drive costs the CPU time.

Limits
- Experimental. Expect low frame rates on a base M1 (around 18 FPS at 1080p on an M1 MacBook Air).
- Effects that need geometry shaders are skipped (Metal has none).
- The screen stays black for some seconds between the menu and the race while it loads.

Problems? Send logs/last-run.log and tell us your Mac model and macOS version.
