@echo off
cd /d "%~dp0\.."
echo === Ehrgeiz Arcade EG1 (Japan Rev.A - Namco System 12) Native x86-64 ===
echo Controls: [5] Insert Coin  [1/Enter] P1 Start  [WASD/Arrows] Joystick
echo           [Z/J] Low  [V/I] High  [C/L] Special  [E] Guard  [F12] Screenshot  [Esc] Quit
recomp\build\ehrgeiz_arcade.exe "%USERPROFILE%\.gemini\antigravity\brain\1f2e0f9c-3f26-4962-b061-083ebc16345a\scratch\extracted\arcade_eg3_main.exe" "%USERPROFILE%\.gemini\antigravity\brain\1f2e0f9c-3f26-4962-b061-083ebc16345a\scratch\extracted\arcade_eg1_jpn.bin" "%USERPROFILE%\.gemini\antigravity\brain\1f2e0f9c-3f26-4962-b061-083ebc16345a\scratch\extracted\arcade_data.bin"
pause
