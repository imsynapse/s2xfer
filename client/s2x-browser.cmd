@echo off
rem Windows launcher for S2X Browser (double-click me)
where pyw >nul 2>nul && (start "" pyw -3 "%~dp0s2x_browser.py" %*) || (start "" pythonw "%~dp0s2x_browser.py" %*)
