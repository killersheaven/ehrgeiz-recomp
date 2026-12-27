# Third-party code in this repo

- **SDL2 2.30.9** in `third_party/SDL2/` (zlib licence, `third_party/SDL2/LICENSE.txt`).
  Upstream: https://github.com/libsdl-org/SDL/releases/tag/release-2.30.9.
  Trimmed copy: `test/`, `visualtest/`, `Xcode*/`, `VisualC*/` and `android-project-ant/` removed; nothing else changed.
  Used for the Linux and Android builds (window, sound, pads, touch) and its Java glue (`android-project/app/src/main/java/org/libsdl/app`) for the Android app.
  Kept inside this repo so the build depends on no other project's folder.
