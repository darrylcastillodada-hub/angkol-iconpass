# angkol-iconpass (PROBE build v0.1)

A small separate lib (`libiconpass.so`) for the NBA 2K27 / 2K20 mobile repack. **It changes nothing in gameplay.**
It only watches how the game handles *icon passing* and writes what it sees to a log, so the real feature can be built with the right numbers.

Planned feature: while Pass is held, small teammate icons appear above the Pass button; slide your finger to one and the game passes to that teammate.
Once the probe answers the open questions, this code is merged into `libdisplayfx`.

## What the probe records (`iconpass_probe.log`)
- Where your finger touched when icon-pass started (= where the Pass button is on your layout)
- Whether "icon-pass held" stays true while you slide your finger away from the Pass button
- Which logical buttons the game checks while icon-pass is held (the teammate icon buttons)
- What `InputGame_GetPlayerIcon` returns for each position and how logical buttons map to physical ones
- The teammate actors the game draws icons for (in draw order), without the ball handler
- Every real pass the game starts: who passes to whom, with which type value
- The game's own "pass target from command" calls: command value, result, and which icon it matched

## Build
Push the repo to GitHub. Actions builds `libiconpass.so` (artifact `libiconpass-arm64-v8a`). Needs no other files.

## Install (MT Manager) - next to displayfx
1. Put `libiconpass.so` in the APK at `lib/arm64-v8a/`.
2. In `pers/shengsheng/windowmod/MyApplication` (smali), in `<clinit>`, keep the displayfx pair and add a second pair before `return-void`:

        const-string v0, "displayfx"
        invoke-static {v0}, Ljava/lang/System;->loadLibrary(Ljava/lang/String;)V
        const-string v0, "iconpass"
        invoke-static {v0}, Ljava/lang/System;->loadLibrary(Ljava/lang/String;)V

3. Re-sign and install.

## Test script (offline match, you on offense with the ball)
1. Hold **Pass** (icons show above the players) for about 3 seconds. Do not release.
2. Still holding, slide your finger slowly to the left, then up, then back. Release.
3. Hold **Pass** again, and with a second finger tap one of the head icons. Repeat for two or three different teammates.
4. Do one normal pass: a quick tap on **Pass**.
5. Close the game and send `iconpass_probe.log` from `Android/data/com.t2ksports.nba2k20and/files/`.

## Safety
- If the game crashes, the log ends with a `CRASH` line naming what the lib was doing.
- To stop the lib from calling any game function itself (it only calls two small helpers, twice), create an empty file named `iconpass_probe_nocalls` in the same folder.
- To remove it completely, delete the two smali lines and `libiconpass.so`.

## Notes for the merge
- Hooks use the game's exported symbols (`dlsym`) and And64InlineHook; touch watching uses GOT patching, which chains with displayfx's own hook.
- The probe logs at most 6000 lines.
