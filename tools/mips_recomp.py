#!/usr/bin/env python3
"""Ehrgeiz now uses the shared killersheaven lifter in %USERPROFILE%\\source\\ps1-lifter
(the owner, 2026-12-19). Same command line as before: mips_recomp.py <psx_exe> <out.c> [prefix]
with prefixes slus (default), ez00, ez00_jpn, arcade. Set PS1_LIFTER to use another copy.
The previous self-contained lifter is kept as mips_recomp_pre_shared.py."""
import os, sys
sys.path.insert(0, os.environ.get("PS1_LIFTER", r"%USERPROFILE%\source\ps1-lifter"))
import mips_recomp as _shared  # noqa: E402

if __name__ == "__main__":
    sys.exit(_shared.main(sys.argv, project="ehrgeiz"))
