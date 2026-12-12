DriveClub Recomp for macOS (Apple silicon, experimental)

You need your own copy of the game: the version 1.28 update folder (it contains eboot.bin) and the base game
folder (it contains game000.dat). No game files are included. Nothing of yours is modified or copied.

Install
1. Unzip the download anywhere you can write to (not a protected folder).
2. This download is not signed by Apple, so macOS blocks it the first time. In Terminal, run once:
       xattr -dr com.apple.quarantine /path/to/the/unzipped/folder
   (or right click start.command, choose Open, and confirm).
3. Apple silicon Macs need Rosetta 2 (the program is an x86_64 build). If it is missing:
       softwareupdate --install-rosetta --agree-to-license

Play
- Double click start.command. The first time it asks for the two game folders, prepares the game (a few minutes)
  and starts it. Later starts go straight in.
- ./start.command --folders chooses the game folders again, ./start.command --repair prepares the game again.
- Saves, settings and logs are in the data folder next to start.command. Logs: data/logs/last-run.log.
- settings.env (create it next to start.command) holds BB_ options, one per line, for example:
       BB_FPS_LIMIT=30
  The README in the docs folder lists them.
- Benchmark: BB_BENCHMARK="track=chile_race_track_v1,car=fe_f12,tod=14,seconds=60" ./start.command
  The result line ("Benchmark: result ...") is in data/logs/last-run.log.
- launcher.command opens the settings launcher. It is experimental on macOS.

Limits
- Experimental. Expect low frame rates on a base M1 (around 18 FPS at 1080p on an M1 MacBook Air).
- Effects that need geometry shaders are skipped (Metal has none).
- The screen stays black for some seconds between the menu and the race while it loads.

Problems? Send data/logs/last-run.log and tell us your Mac model and macOS version.
