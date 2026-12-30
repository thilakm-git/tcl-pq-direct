# tcl-pq-direct

Change the picture settings on a TCL C835 from a computer over the network,
instead of using the TV's remote and menus. Tested on a TCL C835 running an
official, signed TCL beta firmware (build `C05_eu_db-user` / `AR2101`,
Android 11). Other TCL sets built
on the same MediaTek platform probably behave the same way, but the setting
names and numbers may differ.

## What you can do with it

- Switch the picture mode: Standard, Movie, Smart HDR, Sport, Game, PC, Dynamic.
- Set individual things on their own: backlight, brightness, contrast,
  sharpness, colour saturation, gamma, local dimming, black stretch,
  dynamic tone mapping.
- Read back what the TV is currently set to.
- Do all of this without the settings window appearing on screen.

Because it runs from a computer, you can automate the picture: switch to a film
setting for movies and a brighter one for sport, dim the screen in the evening,
and so on.

## Two ways to do it

The first is simple and needs only adb. The second does more and leaves nothing
on screen, but needs root on the TV.

### 1. Whole picture modes, with adb

No root needed, just adb access to the TV.

```sh
adb shell am startservice -n com.tcl.settings/.ShowWindowService \
  -a com.tcl.settings.SHOW_WINDOW \
  --es Type Settings --es ITEM picture_mode \
  --es MOTION SET --es MOTION_VALUE 'Movie'
adb shell am broadcast -a com.tcl.quickmenu.dismiss
```

Modes on English firmware: `Dynamic`, `Standard`, `Movie`, `Smart HDR`,
`Sport`, `Game`, `PC`. A name it does not know does nothing. The same command
with `ITEM picture_brightness` and a `MOTION_VALUE` of 0 to 100 sets brightness.
The settings window flashes on screen briefly while it works.

### 2. Individual settings, nothing on screen (needs root)

This needs a root adb shell on the TV. The root here comes from the firmware
itself: the set runs an official, signed TCL beta build, and that build gives a
root adb shell — `id` returns `uid 0` (SELinux `u:r:su:s0`), with a setuid-root
`su` in the system image at `/system/xbin/su` (`-rwsr-x---`, root:shell). The
build is release-signed (`ro.build.type=user`, `release-keys`, `ro.secure=1`,
`ro.debuggable=0`) and SELinux stays enforced; nothing was added with Magisk or
a custom kernel. A stable retail build is not expected to hand out a root
shell, so method 2 needs a firmware like this beta; method 1 works anywhere.

The picture settings do not go through the normal Android system, so the usual
`adb shell service call` cannot reach them. They run through native code
(`libsitatv.so`) over a separate MediaTek binder channel (`/dev/sbinder`), not
the standard Android one. A rooted shell can open that channel, but the
middleware only answers processes it has signed off on, so a shell of your own
gets nothing back — every read comes back empty and every write does nothing.

The TV's own settings app (`com.tcl.settings`) is one of those trusted
processes, and it already has `libsitatv.so` loaded. So the way through is to
attach to the running settings app and make the calls from inside it. That is
what `pictl` does: it attaches to `com.tcl.settings` with `ptrace`, calls the
picture functions, and detaches. The settings app keeps running untouched.

`pictl` looks the functions up in `libsitatv.so` each time it runs, so a
firmware update does not break it as long as the function names stay the same.

Build it with the Android NDK (32-bit ARM):

```sh
armv7a-linux-androideabi24-clang -O2 pictl.c -o pictl
```

Push it to the TV and run it there as root:

```sh
pictl <pid of com.tcl.settings> tos_picture_set_mode:0:1:1:2 \
                                 tos_picture_set_backlight:0:60:2
```

Each `SYM:arg:arg:...` is one call, up to four integer arguments, passed in
`r0`–`r3`. The function's return value is printed.

The picture-mode call is `tos_picture_set_mode(source, videomode, mode, act)`:

- `source` 0 = current input
- `videomode` 1 = normal video (the settings app uses 1, not 0)
- `mode` the picture-mode number: 0 Standard, 1 Vivid, 2 Mild, 3 User,
  4 Studio, 5 and up HDR / Dolby Vision / HLG families
- `act` 2 = apply and save

Sliders are `tos_picture_set_backlight(source, value, act)` and the same shape
for `tos_picture_set_brightness` (black level), `_contrast`, `_saturation`,
`_sharpness`, `_hue`, and `tos_pq_set_gamma`. Special effects such as black
stretch, local dimming and tone mapping go through
`tos_pq_set_special_effect(type, value, act)`: type 3 black stretch,
10 local dimming, 18 dynamic tone mapping.

## Notes and limits

- Only this one model and firmware has been tried. Treat every name and number
  as yours to check against your own set.
- Method 2 needs a root adb shell. Retail TCL sets do not have one, so only
  method 1 works there.
- Do not call read functions you have not confirmed are safe. At least one
  (`tos_pq_get_decontour_level`) hangs the picture service and makes the TV
  restart itself. The picture service restarting is the worst that happens;
  there is no lasting damage.
- A firmware update may change the numbers. `pictl` resolves the function names
  at run time, so the tool itself survives most updates, but the argument
  meanings might not.

## How it was worked out

Picture mode is reached through `TTvPictureManager` → the JNI library
`libcom_tcl_tv_jni.so` → `libsitatv.so` → `/dev/sbinder`, MediaTek's own binder
transport. The wall is not SELinux and not the user id — a root shell can open
the channel but gets no service handle, because the middleware authorizes
clients per process (a signed token tied to the process). The settings app is
an authorized client, so calling from inside it is what works. Related prior
work: Thibault Herard, "So close to root: reversing an Android TV's secret
binder"; the aerial-tv project's `libsitatv` attempt.
