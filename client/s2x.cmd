@echo off
rem Windows launcher: s2x <command> ...   (uses the "py" launcher, falls back to python)
where py >nul 2>nul && (py -3 "%~dp0s2x.py" %*) || (python "%~dp0s2x.py" %*)
