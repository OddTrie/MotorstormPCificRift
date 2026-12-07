# Steering wheel support (experimental): tester notes

MotorStorm PCific Rift can read a steering wheel. Nobody on the team owns one, so this is a
first try, to be tuned from your logs. Thanks for testing!

## What works so far

- Wheels that Windows sees as DirectInput "driving" devices: Logitech G27/G29/G920/G923,
  Thrustmaster, Fanatec, Moza, Simagic and most others. It also works under Proton on Linux / Steam Deck.
- Steering and pedals go straight to the car at the wheel's full resolution (not through the
  pad's thumbstick).
- Wheel buttons act as pad buttons. The default numbering is the G29/G923 PlayStation layout:
  Cross, Square, Circle, Triangle, right paddle = R1, left paddle = L1, R2, L2, Share = Select,
  Options = Start, R3, L3. The D-pad works as the D-pad.
- Force feedback: a centring spring that gets stronger with speed, a light damper, and the
  game's rumble played as a vibration. Nothing more detailed yet (no grip or road surface).
- A pad keeps working next to the wheel: while the wheel is centred and the pedals are
  released, the pad drives.

## How to turn it on

1. Close the game. In the launcher, press **Wheel...** (bottom row, next to the status text).
2. Tick **Use a steering wheel**. Leave **Write a wheel log** ticked.
3. Settings:
   - **Rotation (degrees)**: how far you turn, lock to lock, for full steering. Default 360.
     Lower = more twitchy, higher = more realistic and slower.
   - **Wheel driver range**: the rotation your wheel's driver is set to (G HUB, Thrustmaster
     control panel, Fanatec tuning menu). Default 900. Set it to match, or steering will be off.
   - **Centre deadzone (%)**: default 2.
   - **Pedal curve**: 1 = linear, 2 = softer at the start of the travel.
   - **Force feedback (%)**: 0 turns it off; default 60.
4. Press OK, then Play.

## What to send back

The log is **`wheel_log.txt` in the game folder** (the Wheel window's **Show log** button opens
the folder). It is overwritten each time you play, so copy it after the run you want to report.

Please send:

1. `wheel_log.txt`.
2. The game log: launcher **Open last log**, the file `play.out.log` in that folder.
3. A few words on what you did and what felt wrong. The most useful run is short:
   - in the menus, press each wheel button once, in order, and each pedal fully once;
   - in a race, turn full left, full right, back to centre; hold the gas; brake; drive a bit.

The log lists every controller found, the axes and force feedback effects your wheel reports,
and then 20 lines a second with the raw axes and buttons, what the game got, the speed, and the
force feedback sent.

## If something is wrong

These go in `launcher.ini` (in the game folder, `[launcher]` section); the launcher passes them
on at the next Play.

- **Steering goes the wrong way**: `wheel_steer_sign=-1`
- **Pedals on the wrong axes** (gas does nothing, brake accelerates, ...): `wheel_axes=steer=X,gas=Y,brake=RZ,clutch=S0`.
  Axes: `X Y Z RX RY RZ S0 S1`. Put `-` in front of a pedal that reads high when released, `+`
  if it reads low (normally it is detected from the first reading, so keep your feet off the
  pedals while the game starts). The log shows which raw column moves when you press a pedal.
- **Buttons wrong**: `wheel_buttons=1=cross,2=square,5=r1,6=l1`. Numbers are the button numbers
  in the log (`button N pressed`). Targets: `cross circle square triangle l1 r1 l2 r2 l3 r3 select start up down left right lean_fwd lean_back none`.
- **Wheel not found** (log says `no wheel found`): `wheel_device=` part of its name as the log's
  `controller:` lines show it.
- **Steering not reaching the car at all**: `wheel_padaxes=1` also puts the wheel on the pad's
  stick and triggers (lower resolution, but it shows whether the problem is the game side).
- `wheel_clutch=handbrake` makes the clutch pedal the handbrake.

## For developers

Code: `ps3recomp/libs/input/pad_wheel_win.inc` (DirectInput reader, mapping, force feedback,
log), hooked into `cellPad.c`; the car controls come from the JoyStickControls getter hooks in
`src/autopilot.cpp` (`cellPad_wheel_axis`, speed from Competitor +0x3D0). Launcher settings map
to environment variables `MS_WHEEL`, `MS_WHEEL_DEGREES`, `MS_WHEEL_RANGE`, `MS_WHEEL_DEADZONE`,
`MS_WHEEL_PEDAL_CURVE`, `MS_WHEEL_FF`, `MS_WHEEL_LOG`, `MS_WHEEL_AXES`, `MS_WHEEL_BUTTONS`,
`MS_WHEEL_DEVICE`, `MS_WHEEL_STEER_SIGN`, `MS_WHEEL_CLUTCH`, `MS_WHEEL_PADAXES`.
`MS_WHEEL_SIM=1|left|right` fakes a wheel (no device opened) to test the mapping and the game
hook without hardware.
