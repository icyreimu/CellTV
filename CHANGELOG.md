# Changes

## 0.2.1

Fixes leftovers of the playback bar in the black strips of widescreen films.

- First version published on GitHub. The README explains how to install it and add your channels.

## 0.2.0

Controller icons, animations, a playback bar that hides itself, and updates from within CellTV.

- The bar at the bottom goes away after 5 seconds, also with the details switched on. Triangle hides
  or shows it at once.
- Real controller icons in all button hints.
- Animations: lists scroll and the highlight slides, sections and screens fade in, the bar glides over
  the picture. They can be switched off in Settings.
- Updates: CellTV looks for a new version when it starts and installs it when you choose to. The
  check at start can be switched off.
- The highlight no longer jumps into a section by itself when its list has loaded.
- The details line no longer shows the previous channel's format after an error.

## 0.1.4

Fixes video freezing a few seconds into a channel, slow channel changes, and a crash.

- The crash happened when a channel started with incomplete video.
- Memory for the video decoder is reserved once.

## 0.1.3

Logs in with Xtream Codes by itself when a provider refuses the playlist download (often error 884).

## 0.1.2

Fixes a crash at start.

- The sound thread ran before the player was ready.
- Plain time stamps for the video decoder; the details line shows the real picture size.

## 0.1.1

Fixes the on-screen keyboard not opening and https addresses not working.

- Fixes overlapping messages on the first screen.

## 0.1.0

First version.
