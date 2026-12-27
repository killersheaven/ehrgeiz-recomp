@echo off
cd /d "%~dp0\.."
echo === KLRS-011: Ehrgeiz: God Bless the Ring (PS1 Japan SLPS-01750) Native x86-64 ===
echo Controls: [WASD / Arrows / Pad D-Pad or Stick] D-Pad   [Enter / Pad Start] Start   [Space / Pad Back] Select
echo           [Z/J / Pad A] Cross   [X/K / Pad B] Circle   [C/L / Pad X] Square   [V/I / Pad Y] Triangle   [Q/E / LB/RB] L1/R1
echo Display:  [F1] Resolution (1x-4x)   [F2] Aspect (4:3/16:9/Stretch)   [F3] Filter   [F11 / Alt+Enter] Fullscreen   [F12] Shot   [Esc] Quit
recomp\build\ehrgeiz_jpn.exe "recomp\extracted\jpn_EZ00.EXE" "psx\jpn\Ehrgeiz - God Bless the Ring (Japan)\Ehrgeiz - God Bless the Ring (Japan).bin" %*
pause
