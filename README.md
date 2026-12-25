# CellTV

An IPTV player for the PlayStation 3 with custom firmware or HEN, based on
[OpenTV](https://github.com/opentvproject/opentv). Written in C, using the console's own video decoder.

![The channel list, with channel icons switched on](docs/images/browse.png)

| | |
|---|---|
| ![Watching a channel](docs/images/playing.png) | ![Settings](docs/images/settings.png) |

CellTV contains no channels. You add your own provider or playlist; use only sources you are entitled to.

## What it does

- Xtream Codes logins (live TV, films, series, now/next) and M3U playlists
- Favourites, resuming films, categories, lists of 30,000 channels and more
- Channel icons, if you switch them on in Settings. Only the ones on the screen and the next few pages are
  loaded, never while you watch, and they are kept on the hard drive (32 MB at most)
- H.264 up to 1080p and MPEG-2 video; AAC, MP2, MP3, AC-3 and E-AC-3 sound, played in stereo
- http and https, HLS, and logging in from a playlist link when the provider blocks the playlist
- Updates from within the program

It cannot play HEVC (H.265), 4K or 10-bit video: the console's decoder does not support them and its
processor is far too slow to do it without one. There is no full TV guide, recording, catch-up, subtitles
or choice of audio track, and DRM-protected channels do not play. Nor do channels that are only sent as DASH
(`.mpd`); if the same server also has the channel as HLS, CellTV looks for that by itself. Some broadcasters
only let viewers in their own country watch.

## Install

1. Download `CellTV.pkg` from the [latest release](../../releases/latest).
2. On a PS3: copy it to a FAT32 USB drive, enable HEN if you use it, then open
   **Package Manager > Install Package Files**. In RPCS3: **File > Install Packages/Raps/Edats**.
3. Start CellTV from the Game column.

## Add your channels

Choose **Log in with Xtream Codes** or **Enter a playlist address**. To avoid typing, put one of these on
the top level of a USB drive and choose **Import from a USB drive**:

- `celltv.txt`, for example:

      type=xtream
      url=http://server.example:8080
      username=me
      password=secret

  or, for a playlist address:

      type=m3u
      url=http://server.example/list.m3u

- `playlist.m3u`, the playlist itself.

Your login is stored unencrypted on the console, in `/dev_hdd0/game/CLTV00001/USRDIR/source.txt`.

## Buttons

| Button | Lists | Watching |
|---|---|---|
| Cross | Open, play | Pause a film; show or hide the bar on live TV; try again after an error |
| Circle | Back | Stop |
| Square | Add or remove favourite | Same |
| Triangle | | Hide or show the bar at once; it also goes away after 5 seconds |
| Up / Down | Move | Change channel |
| Left / Right | Switch column | Back 10 s, forward 30 s in a film |
| L1 / R1 | Page | Change channel; 5 minutes in a film |
| L2 / R2 | Switch section | |
| Select | | Technical details |

## Updates

When it starts, CellTV asks GitHub whether there is a newer version. It only tells you; nothing is
installed until you choose **Install version …** in Settings. The download is checked before it replaces
anything, and the previous program stays next to it as `EBOOT.OLD`. The check sends nothing about you or
your channels, and **Look for updates at start** turns it off.

## If something goes wrong

CellTV writes `/dev_hdd0/game/CLTV00001/USRDIR/log.txt`, a new one each time it starts; the one from the time
before is `log-before.txt`, next to it. In RPCS3 they are in the folder of RPCS3, under
`dev_hdd0/game/CLTV00001/USRDIR`. Copy the one that shows the problem and [open an issue](../../issues/new/choose). It can contain your server's name, but
not your password. Remove the server's name before posting it.

## More

[Changes](CHANGELOG.md) · [Building](docs/BUILDING.md) · [Testing](docs/TESTING.md) ·
[Contributing](CONTRIBUTING.md) · [Notices](NOTICE.md)
Based on [OpenTV](https://github.com/opentvproject/opentv).

GNU General Public License, version 3 or later. No warranty. Not affiliated with OpenTV or Sony.
Screenshots show invented channels and test pictures.
