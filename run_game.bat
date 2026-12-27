@echo off
REM SPDX-License-Identifier: GPL-3.0-or-later
REM Launch your locally built Panzer Dragoon Orta runner on Windows.
setlocal
py -3 "%~dp0tools\run_game.py" %*
