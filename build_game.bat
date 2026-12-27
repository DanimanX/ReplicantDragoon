@echo off
REM SPDX-License-Identifier: GPL-3.0-or-later
REM Build your local Panzer Dragoon Orta runner on Windows from a user-owned Xbox ISO.
setlocal
py -3 "%~dp0tools\build_game.py" %*
