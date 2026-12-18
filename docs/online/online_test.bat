@echo off
rem Starts the launcher with the online settings. Put this next to DriveClub.exe.
cd /d "%~dp0"
set DC_ONLINE=1
set DC_NP_LOCAL=Player
rem Only in a diagnostics build (DC_DIAGNOSTICS=ON):
rem set DC_GPU_LOG=info
rem set DC_GPU_LOG_ONLY=Lib.Np,Lib.User
start "" ".\DriveClub.exe"
