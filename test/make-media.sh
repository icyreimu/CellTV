#!/bin/sh
# Makes the test channels and films for test/provider.py in test/media. Needs ffmpeg with x264 and x265.
set -e
cd "$(dirname "$0")"; mkdir -p media/hls; cd media
F="ffmpeg -hide_banner -loglevel error -y"
sound() { echo "-f lavfi -i sine=frequency=$1:sample_rate=48000"; }
$F -f lavfi -i testsrc2=s=1280x720:r=25 $(sound 440) -t 60 -c:v libx264 -preset veryfast -b:v 3M -g 50 -pix_fmt yuv420p -c:a aac -ac 2 live.ts
$F -f lavfi -i testsrc2=s=720x576:r=25 $(sound 330) -t 40 -c:v mpeg2video -b:v 4M -g 12 -pix_fmt yuv420p -c:a mp2 -ac 1 sd.ts
$F -f lavfi -i testsrc2=s=1920x1080:r=25 $(sound 550) -t 40 -c:v libx264 -preset veryfast -b:v 6M -g 50 -pix_fmt yuv420p -c:a ac3 -ac 1 hd.ts
$F -f lavfi -i testsrc2=s=1920x1080:r=50 $(sound 660) -t 40 -c:v libx264 -preset veryfast -b:v 4M -flags +ildct+ilme -g 50 -pix_fmt yuv420p -c:a aac -ac 6 i50.ts
$F -f lavfi -i testsrc2=s=640x360:r=25 $(sound 440) -t 10 -c:v libx265 -x265-params log-level=error -pix_fmt yuv420p -c:a aac -ac 1 hevc.ts
$F -f lavfi -i testsrc2=s=1920x1080:r=24 $(sound 440) -t 90 -c:v libx264 -preset veryfast -b:v 6M -g 48 -bf 3 -pix_fmt yuv420p -c:a ac3 -ac 6 film.mp4
# a widescreen film, with black strips above and below
$F -f lavfi -i testsrc2=s=1280x536:r=24 $(sound 440) -t 40 -c:v libx264 -preset veryfast -b:v 3M -g 48 -pix_fmt yuv420p -c:a aac -ac 2 wide.ts
# soft moving colours, for screenshots
$F -f lavfi -i "gradients=s=1280x720:r=25:x0=0:y0=0:x1=1280:y1=720:c0=0x0b1c3d:c1=0x3a5fcd:c2=0xe0708a:c3=0xf5c16c:nb_colors=4:speed=0.02:seed=7" $(sound 440) -t 30 -c:v libx264 -preset veryfast -b:v 3M -g 50 -pix_fmt yuv420p -c:a aac -ac 2 demo.ts
# picture and sound as streams of their own, in pieces of MP4, as the big broadcasters send them
mkdir -p cmaf; $F -i live.ts -map 0:v -c copy -f hls -hls_time 4 -hls_list_size 0 -hls_segment_type fmp4 -hls_fmp4_init_filename v.mp4 -hls_segment_filename 'cmaf/v%d.m4s' cmaf/v.m3u8
$F -i live.ts -map 0:a -c copy -bsf:a aac_adtstoasc -f hls -hls_time 4 -hls_list_size 0 -hls_segment_type fmp4 -hls_fmp4_init_filename a.mp4 -hls_segment_filename 'cmaf/a%d.m4s' cmaf/a.m3u8
# the same as DASH, written by FFmpeg
mkdir -p dash/film; $F -i film.mp4 -c:v copy -c:a aac -ac 2 -f dash -seg_duration 4 dash/film/film.mpd
$F -i live.ts -c copy -f hls -hls_time 4 -hls_list_size 0 -hls_segment_filename 'hls/v%d.ts' hls/v.m3u8
printf '#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=9000000,RESOLUTION=3840x2160,CODECS="hvc1.1"\nbad.m3u8\n#EXT-X-STREAM-INF:BANDWIDTH=3000000,RESOLUTION=1280x720\nv.m3u8\n#EXT-X-STREAM-INF:BANDWIDTH=100000,RESOLUTION=320x180\nlow.m3u8\n' > hls/master.m3u8
printf '\357\273\277#EXTM3U url-tvg="http://x"\n#EXTINF:-1 tvg-id="a.b" tvg-chno="7" group-title="News, World",Channel One, HD\n#EXTVLCOPT:http-user-agent="My Agent/1.0 (x)"\n#EXTVLCOPT:http-referrer=http://ref.example/\nhttp://127.0.0.1:8099/hls/master.m3u8\n#EXTINF:-1 group-title="Films",A film\nhttp://127.0.0.1:8099/film.mp4\nhttp://nolabel/\n#EXTINF:-1 tvg-name="Fallback",\nhttp://127.0.0.1:8099/missing.ts\n' > list.m3u
ls -la
