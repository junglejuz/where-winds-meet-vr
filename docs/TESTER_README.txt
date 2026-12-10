WHERE WINDS MEET VR - tester build 0.10.51 (DirectX 12)
======================================================
A VR mod for Where Winds Meet: real 3D for both eyes, head tracking, the game's HUD on a panel in front of you,
DLSS. This is a TEST build. Please report what you see (section 7).

IMPORTANT: this is an online game with an account. The mod is a DLL the game loads; it does not touch the
network or the game's files. Nobody has been banned in our testing, but nobody can promise that it stays so.
Use it at your own risk.


1. WHAT YOU NEED
----------------
- The game set to DirectX 12 (section 3). The mod does nothing useful in DirectX 11.
- An NVIDIA RTX card (the mod is built around DLSS). Developed on an RTX 5090; an RTX 3080 Ti runs it at
  reduced resolution.
- SteamVR, set as the OpenXR runtime (SteamVR > Settings > OpenXR > "Set SteamVR as OpenXR runtime").
- Windows' "Hardware-accelerated GPU scheduling" must be OFF (Settings > System > Display > Graphics >
  Default graphics settings, then restart the PC). With it on, the game's HUD and menus stick to the corners
  of your view and the picture has no depth.
  The mod checks this at start: if it is on, the first page of the settings panel shows a red warning.
- SteamVR must NOT run as administrator. (The game itself asks for administrator rights; that is normal.)
- A gamepad is recommended.


2. INSTALL
----------
Copy  dxgi.dll  next to wwm.exe:
       <game install>\wwm_standard\Engine\Binaries\Win64r\
(If your install has no such folder, search the install for wwm.exe and use the folder it is in.)

That is all. Start SteamVR first, then the game.

LOGGING IN: the headset shows the game as soon as it starts loading, but the game's login window opens on the
desktop and is not visible in the headset. While it is open the headset shows a notice, "Log in on the desktop".
Log in at the monitor, or open the desktop view in the SteamVR dashboard and click Log In there.

At the first start the mod creates its own folder
%LOCALAPPDATA%\WWMVR  (Win+R, type %LOCALAPPDATA%, Enter) with its settings (config.txt), its log (wwmvr.log)
and later your pictures and recordings.

Uninstall: delete dxgi.dll from the game folder. Delete the WWMVR folder if you want the settings gone too.
Starting over with fresh settings: delete config.txt in the WWMVR folder.


3. GAME SETTINGS
----------------
- DirectX 12: in the game's launcher settings choose DirectX 12 (Steam: pick the DirectX 12 launch option).
  The first DirectX 12 start compiles shaders for a few minutes. If the title screen asks "DirectX version
  change detected. Reset the display settings?" you can press Esc to keep yours.
- In the game's graphics settings: switch DLSS Super Resolution ON (Quality or Balanced). The mod runs a second
  DLSS for the right eye and can force the DLSS model (panel: "DLSS model preset").
- Frame generation OFF. Frame generation and ray reconstruction are not supported.
- DLSS at native resolution (DLAA) and DLSS 5 have worked for one tester (RTX 5090). They cost a lot of frame
  rate: the mod renders every frame twice.
- An NVIDIA driver message box may appear while the game loads. Click it away.
- The game window changes its size and shape when you enter the world: the mod sets it to the headset's
  picture. Leave it alone.


4. CONTROLS
-----------
Hold L3 + R3 (both stick clicks), or Insert     the mod's settings panel
Hold L3 + LT for a third of a second             flat screen <-> 3D (see section 5)
F9                                               recentre the view (also in the panel)
F11                                              save pictures of both eyes into the mod folder
Ctrl + F12                                       record 30 seconds of what the headset shows (for reports)
Ctrl + F11                                       save the last 30 seconds that were just shown

Settings worth knowing (panel, page "View"):
- Render mode: Native (both eyes every frame), AFR (one eye per frame: about twice the frame rate, slight
  ghosting around characters), Flat (flat screen).
- FIXED in 0.10.51: the game update of 10 December 2026 broke the mod (flat picture, no head tracking, no 3D). The mod
  held two addresses inside the game; every update moves them. It now searches for them at each start, so most
  updates should no longer need a new build. If a later update breaks it again, the log says so in its "camera:"
  lines near the top (section 7).
- FIXED in 0.10.48: enemy level marks and health bars were missing in VR for the rest of the session after the
  first zoom, crouch or wind sense.
- NEW in 0.10.49 / 0.10.50: enemy level marks and health bars are drawn into the eye pictures, over the enemy,
  instead of on the HUD panel (where they slid against your head). Panel, page "HUD", "Enemy level marks / health
  bars": "On the enemy" (at the enemy's depth), "On the enemy, far" (same place, no depth), "On the HUD panel" (as
  before; use this if an eye freezes or HUD pieces appear fixed in one eye, and report it).
  Quest and chest markers are still on the HUD panel.
- FIXED in 0.10.42: freeze in Native stereo (picture stops, sound goes on; also during the world load). Two threads
  waited for each other: one of the mod's inside the graphics driver, one of the driver's inside the mod. The mod no
  longer calls into Direct3D while it holds its own lock.
- NEW in 0.10.42: in Alternate eye and Stereo Rebuild the game is held to the headset's refresh rate (panel, Debug
  page: "AFR / Stereo Rebuild: cap game to headset rate", config FrameCap). Running free it filled the GPU and the
  headset itself only got half its frames (fpsVR 37 - 46 while the panel said 110).
- 0.10.41 (diagnostic): 0.10.40 froze during the world load on one PC (Native stereo, foveated DLSS on). When no
  frame is presented for 5 s the log now gets "stall:" lines with the call stacks of the render thread and of every
  thread inside the mod. The left-eye motion copy no longer runs with foveated DLSS (it was unused there). The HAGS
  warning shows only when HAGS is on and the mod could not adapt to it.
- FIXED in 0.10.40: Alternate eye (AFR) and Stereo Rebuild ran at about a third of their speed on some PCs since
  0.10.21d, with CPU and GPU nearly idle. The check for "another camera draws this scene" (character creator) read
  the frame's constants out of slow upload memory. The log now has a "scene check cost:" line every 5 s.
- NEW in 0.10.39 (from junglejuz): with HAGS on, stereo and the HUD panel keep working (setting FollowWrapperBuffers,
  1 = automatic). Native stereo with DLSS: the right eye gets its own motion vectors (no smear while turning) and
  reuses the left eye's grass bending map. Panel, Debug page: "Native: right-eye DLSS motion fix" 4 / 2 / 0 and
  "Native: right eye reuses grass map" 1 / 0 (0 = as before). The motion fix is not active with foveated DLSS.
- NEW, experimental - render mode "Stereo Rebuild": one eye is drawn per frame and the other is rebuilt from it, so both
  eyes are new every frame at close to the frame rate of AFR. Native is still the default; switch in the panel
  (View page) and switch back if it looks wrong. Look for: flicker at the edges of close things (characters,
  weapons, grass), and hair or effects that seem to jump. Please report what you see.
  To compare (panel, Debug page): "Stereo Rebuild: seamless infill edges" 1 / 0, "AFR / Stereo Rebuild: DLSS history per
  eye" 1 / 0 (look while turning the head), "Stereo Rebuild: show rebuilt areas" 1 tints everything that was filled in.
- Resolution scale: the first thing to lower when the frame rate is too low.
- Foveated DLSS: DLSS on the centre of each eye only. About 15 % faster; the edge of the picture is softer.
- World scale, sharpening, level horizon, DLSS model preset.
The mod starts in Native 3D at the headset's recommended resolution. Suggested changes if you have the GPU for
it: Foveated DLSS on, DLSS model preset M, sharpening around 3.5.
Page "HUD": distance, size and height of the HUD panel.

Aiming the bow (hold LT + RT): the HUD panel moves out to 10 m and grows with it, so it looks the same size but
the crosshair sits at the target's depth instead of doubling in front of it, and is centred on eye level.
Page "HUD": "Far HUD while aiming"
(on / off) and "HUD distance while aiming".

Head aim (EXPERIMENTAL, off by default): page "HUD", "Aim with (while LT + RT held)" = Head. While LT + RT are
held the arrow goes where you look: the view stays with your head, the mod steers the game's camera there, and
your own right stick turns the view. The crosshair shows where the camera really points.
Set the game's controller sensitivity to maximum, so the camera can keep up with your head.
"Head aim steers the camera by": Right stick (default, for gamepad play) or Mouse (only if you play with
keyboard and mouse: with a gamepad the game puts the bow away as soon as it sees mouse movement).
Note that this feeds the game input the mod generates - see the warning at the top about online play.


5. WHEN A SCREEN LOOKS WRONG: L3 + LT
-------------------------------------
Some screens of the game are not made for 3D. If a screen hangs in front of your face, does not react to your
head or shows the HUD tilted, hold L3 + LT: the mod switches to a flat screen. Hold it again to go back to 3D.
If you press L3 + LT by accident in fights, pick another combo in the panel: page "View", "Flat screen <-> 3D
button combo" (Off, L3 + LT, L3 + Start or R3 + Back).
The switch is not saved; the next start is in the mode set in the panel.

The title screen, the login and movies are shown on the flat screen automatically. The mod also notices
the character creator and the in-game wardrobe (a second camera films the character there) and shows them flat.
If that automatic switch ever misfires (the picture jumps between flat screen and 3D in a cutscene), open the
panel, page "View", and switch off "Flat screen for portrait scenes"; L3 + LT still works by hand.


6. KNOWN PROBLEMS
-----------------
- HUD and menus stuck in the corners of the view and no 3D depth: switch off Hardware-accelerated GPU
  scheduling in Windows (section 1).
- Character creator and cutscenes are the least tested part of this build. If a creator page appears in 3D
  (hanging in front of your face), use L3 + LT. If a cutscene jumps between flat screen and 3D, see section 5.
- The first 20 seconds after loading into the world look washed out: the game's lighting warms up. Normal.
- AFR mode: slight ghosting around moving characters.
- Stereo Rebuild: new and not yet tried in a headset by us. Things without depth (some hair, particles, glows) can flicker.
- Fog and light shafts can differ slightly between the eyes.
- After a game update: if the picture is flat and does not follow your head, the update moved something the mod
  cannot find by itself. Send the log (section 7) and play flat until a new build is out.
- Quest and chest markers sit on the HUD panel and slide when you turn your head.
- Do not change the resolution scale while a recording is running (the recorder can crash the game).
- One freeze of the whole game during a cutscene has been seen once (build 0.10.21c). If it happens to you,
  send the log (section 7).


7. REPORTING
------------
Send:  %LOCALAPPDATA%\WWMVR\wwmvr.log  (the log of the last start; wwmvr_prev.log is the start before) and
config.txt from the same folder. Say where in the game you were and what you saw.
For anything visual, press Ctrl + F12 while it happens and send the newest folder under
%LOCALAPPDATA%\WWMVR\recordings\  (video, head poses and log of those 30 seconds).
