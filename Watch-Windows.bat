@echo off
rem Панель управления PocketWatch: прошивка и настройка часов. Открывает docs\index.html в Chrome или Edge (Web Serial / Web Bluetooth).
chcp 65001 >nul
set "PAGE=%~dp0docs\index.html"
if not exist "%PAGE%" (
  echo Не найдена панель управления: "%PAGE%"
  pause
  exit /b 1
)
if exist "%ProgramFiles%\Google\Chrome\Application\chrome.exe" (start "" "%ProgramFiles%\Google\Chrome\Application\chrome.exe" "%PAGE%" & exit /b)
if exist "%ProgramFiles(x86)%\Google\Chrome\Application\chrome.exe" (start "" "%ProgramFiles(x86)%\Google\Chrome\Application\chrome.exe" "%PAGE%" & exit /b)
if exist "%LocalAppData%\Google\Chrome\Application\chrome.exe" (start "" "%LocalAppData%\Google\Chrome\Application\chrome.exe" "%PAGE%" & exit /b)
if exist "%ProgramFiles%\Microsoft\Edge\Application\msedge.exe" (start "" "%ProgramFiles%\Microsoft\Edge\Application\msedge.exe" "%PAGE%" & exit /b)
if exist "%ProgramFiles(x86)%\Microsoft\Edge\Application\msedge.exe" (start "" "%ProgramFiles(x86)%\Microsoft\Edge\Application\msedge.exe" "%PAGE%" & exit /b)
where msedge >nul 2>&1
if not errorlevel 1 (
  start "" msedge "%PAGE%"
  exit /b
)
where chrome >nul 2>&1
if not errorlevel 1 (
  start "" chrome "%PAGE%"
  exit /b
)
echo Установите актуальный Google Chrome или Microsoft Edge.
pause
exit /b 1
