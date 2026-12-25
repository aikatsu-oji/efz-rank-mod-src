@echo off
rem efz_rank_mod を有効にする: EfzModManager.ini で、efz_rank_mod=1 にして、本家の efz_netplay_mod を 0（無効）にする。
rem このファイルを、EfzModManager.ini と同じフォルダー（efz.exe のフォルダー）に置いて、ダブルクリックする。
rem 本家の efz_netplay_mod.dll と efz_rank_mod.dll を同時に有効にすると、同じ関数を二重にフックして、おかしくなるため。
setlocal
cd /d "%~dp0"
if not exist "EfzModManager.ini" (
  echo EfzModManager.ini が、見つかりません。efz.exe と同じフォルダーに置いて、もう一度実行してください。
  pause
  exit /b 1
)
if not exist "mods\efz_rank_mod\efz_rank_mod.dll" (
  echo mods\efz_rank_mod\efz_rank_mod.dll が、見つかりません。先に、mod を配置してください。
  pause
  exit /b 1
)
copy /y "EfzModManager.ini" "EfzModManager.ini.bak" >nul
powershell -NoProfile -ExecutionPolicy Bypass -Command ^
 "$p='EfzModManager.ini'; $enc=[Text.Encoding]::GetEncoding(28591); $t=[IO.File]::ReadAllText($p,$enc);" ^
 "if($t -match '(?m)^efz_netplay_mod=1'){ $t=[regex]::Replace($t,'(?m)^efz_netplay_mod=1','efz_netplay_mod=0'); $off=1 } else { $off=0 };" ^
 "if($t -match '(?m)^efz_rank_mod=\d'){ $t=[regex]::Replace($t,'(?m)^efz_rank_mod=\d','efz_rank_mod=1') } else { $t=[regex]::Replace($t,'(?m)^\[Mods\][^\r\n]*','$0'+\"`r`n\"+'efz_rank_mod=1',1) };" ^
 "[IO.File]::WriteAllText($p,$t,$enc)"
if errorlevel 1 (
  echo 書き換えに失敗しました。EfzModManager.ini.bak が、元のファイルです。
  pause
  exit /b 1
)
echo.
echo 完了しました: efz_rank_mod=1 / 本家の efz_netplay_mod は、無効（0）にしました。
echo 元の設定は、EfzModManager.ini.bak に残してあります。ゲームを起動し直してください。
echo.
pause
