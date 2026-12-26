# Changes

## 0.3.2

Plays DASH channels (.mpd), and more channels with inserted advertisements. Reloading keeps the icons.

- Plays channels sent as DASH, with one picture and one sound: the best picture that the PS3 can decode, and
  the first language. Copy-protected ones still do not play, and CellTV says so.
- Channels whose playlists use addresses with `../` now play. Before, the server answered with error 400.
- If a server breaks off a secure connection right at the start, CellTV tries once more.
- **Reload channels** downloads the icons again, but keeps showing the old ones until the new ones are there.

## 0.3.1

More free channels play: those behind forwarding addresses, and those with separate sound. Icons load further ahead.

- Channels whose address forwards to another server now play. Before, CellTV looked for the pieces of the
  channel on the first server and said "No picture or sound found in this stream".
- Channels that offer several versions with separate sound start faster: CellTV picks one version, instead of
  opening all of them.
- Picture and sound stay together when the time in a channel jumps, for instance around advertisements.
- Channels sent in pieces of MP4 no longer use more and more memory while you watch.
- Channels sent as DASH: CellTV looks for the same channel as HLS on that server.
- Says why a channel does not play: not offered in your country, DASH only, or a web page instead of a channel.
- Icons: loads three pages ahead instead of one, waits longer for slow servers, and no longer starts over when
  you scroll. If a server does not answer, CellTV asks again every few seconds.
- Keeps the log of the time before as `log-before.txt`, and writes down which server a problem came from.

## 0.3.0

Channel icons (off by default, see Settings), and faster lists, channel changes and https.

- Icons: switch them on with **Channel icons** in Settings. CellTV loads the icons of the rows on the
  screen and the next few, once the list stands still, and nothing while something plays. They are shrunk
  once and kept on the hard drive (32 MB at most), so later they appear at once. **Reload channels**
  loads them again.
- Lists load two to three times as fast and need a third less memory (measured in the simulator, not on a
  console), and opening Favourites takes a fraction of the time.
- Connections and https sessions are used again, so channel changes skip most of the work of connecting.
  Channels sent in short pieces (HLS) no longer connect anew for every piece.
- Changing channels never waits for the programme information of the channel before.
- Passing by a section no longer starts loading it, and the update check waits for the channel list.
- Emoji in channel names no longer make the console read three of its font files.
- Fixes a rare crash while watching: video data was handed between threads without protection.
- Fixes the network failing after hundreds of channel changes on a console: memory that its network
  library keeps for each thread was never given back.
- Quitting closes the decoder and the connection first.
- Trying again after an error, in a film from a playlist, no longer changes what Square adds to the
  favourites.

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
