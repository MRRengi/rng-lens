# rng-lens - where we are

DONE
- v0.1: phone camera -> HW encoder (zero copy) -> PC (GPU decode, OpenGL) -> virtual camera "Lens" (called "rng-lens" before 1.3.0).
  Tested by Maks on a real phone: works
- v0.2: phone mic (Opus / AAC, voice / raw) -> PC playback; one-file installer; CI releases; GitHub repo.
  Tested by Maks: works
- v1.0 phone: heat guard (Android thermal forecast -> fps / resolution / bitrate steps, back up when cool),
  streaming with the screen locked (foreground service + Stop notification), MIUI hint
- v1.0 PC: battery / temperature / heat warning / stream timer at the top, temperature graph;
  effects on the GPU (looks, colour, sharpen, skin smoothing, night mode); background blur / picture and
  auto-frame (ONNX Runtime on a worker thread); tray, start with Windows, hotkeys;
  optional second phone + camera "Lens 2"; installer with both cameras, runtime and models
- Benches green: bench.sh 8/8 (thermal policy, discovery, video x4, Opus + AAC tone),
  effects_bench 11/11 (every effect measured against a baseline), wine-bench 3/3 (Windows build,
  two phones, both cameras deliver), sound-bench (real playback), installer install/uninstall under Wine,
  effects from the installed copy under Wine

- v1.0.0 released on GitHub (CI with signing secrets)
- v1.0.1: zoom / focus / exposure / torch from the PC work again (broke in 1.0); auto-frame follows
  smoothly (filtered detections, dead zone, spring) instead of twitching. Released

- v1.0.2: project website + privacy policy (site/), store texts (fastlane/), stable download links
- v1.1.0: Apple-style redesign. PC: sidebar + preview + inspector, grouped cards, switches, segmented
  controls, frosted-glass toolbar over the preview, Inter font, light / dark with Windows (or forced in
  Settings), orange accent. Phone: iOS-style grouped screen, light / dark with the system

- v1.1.1: installer replaces camera DLLs that call apps still hold (rename aside, delete on reboot);
  releases carry exactly two files
- v1.2.0: pause ("Be right back", blurred) on the glass toolbar, Ctrl+Alt+P and the tray; when the phone
  drops out the camera keeps the last frame with "Reconnecting..."; in-app update (GitHub release check,
  one click downloads and starts the installer); exposure on the face (phone meters AE on the face the PC
  finds). Checked: several apps reading the camera at once already works (Wine, 2 readers)

- v1.2.1: found on Maks's Poco over adb: the phone still ran 1.0.0 (camera controls bug fixed in 1.0.1).
  The PC app now detects an old phone app and updates it over USB in one click; the phone reports its
  version. Auto-frame retuned (catches up faster than 1.0, still steady); webcam stock photo in README/site

*WE ARE HERE*
- Maks: install 1.2.0: pause, pull Wi-Fi mid-call, face exposure against a window, the phone screen design;
  tell what exactly Teams showed (which camera picked, which other apps were open)
- Maks: turn on GitHub Pages (Settings > Pages > GitHub Actions)
- Maks: AlternativeTo, GitHub topics, awesome-list PRs (promo kit); Reddit r/SideProject + X posts

AHEAD
- Fix what the real phone / real GPU show
- v2: camera for several apps at once (the Teams "in use" error), Windows 11 Media Foundation camera
- Google Play (targetSdk 36, camera+mic service types, AAB, privacy page), F-Droid; support button on PC
- Windows 11 Media Foundation camera (Windows Camera app), iOS app
