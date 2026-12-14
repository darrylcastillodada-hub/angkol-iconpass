# angkol-iconpass (PROBE build v0.2)

A small separate lib (`libiconpass.so`) for the NBA 2K27 / 2K20 mobile repack. **It changes nothing in gameplay.**
It only watches how the game handles *icon passing* and writes what it sees to a log, so the real feature can be built with the right numbers.

Planned feature: while Pass is held, small teammate icons appear above the Pass button; slide your finger to one and the game passes to that teammate.
Once the probe answers the open questions, this code is merged into `libdisplayfx`.

## What v0.1 taught us (from a real log)
- `InputGame_GetIconPassButtonHeld` is never true on this build, so v0.1 never saw a "hold".
- Holding Pass (logical button 17) makes the game call `Mvs_ComputePassTargetFromCommand(player, command=1, n=0, flag=0)` **every frame**. Its result is the teammate the game would pass to, and it changes while you hold.
- `Mvs_StartPass(from, to, type)` then receives that same target. Type is 0 for normal passes; one pass had type 256.

## What v0.2 records (`iconpass_probe.log`)
- "Pass-target mode" begin/end (= the game calling the function above), with the targets returned, in order
- Every change of that target (not every frame), so the log stays small
- Every logical-button press/release/hold change, with the touch-down that happened just before (= where each virtual button is on screen)
- Every touch down/up, and finger movement while the Pass button is in use
- Which actors get a pass icon (`Bhv_IsPlayerShowingPassIcons`, `PASS_ICON_*::ShouldShow`, `DrawPlayPassIcon`)
- `InputGame_GetPlayerIcon` for positions 0..6 and the logical->physical button map (first two holds only)
- Every real pass the game starts, with the index of the target in the hold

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
Delete the old `iconpass_probe.log` first.
1. Hold **Pass** for about 3 seconds with one finger and release.
2. Hold **Pass**, slide the finger slowly left, then up, then back, release.
3. Hold **Pass** and with a second finger tap a head icon. Do this for three different teammates.
4. Do one quick tap on **Pass**.
5. Close the game and send the file `iconpass_probe.log` (as a file, not pasted text) from `Android/data/com.t2ksports.nba2k20and/files/`.

## Safety
- If the game crashes, the log ends with a `CRASH` line naming what the lib was doing.
- To stop the lib from calling any game function itself (it only calls two small helpers, twice), create an empty file named `iconpass_probe_nocalls` in the same folder.
- To remove it completely, delete the two smali lines and `libiconpass.so`.

## Notes for the merge
- Hooks use the game's exported symbols (`dlsym`) and And64InlineHook; touch watching uses GOT patching, which chains with displayfx's own hook.
- The probe logs at most 9000 lines.
