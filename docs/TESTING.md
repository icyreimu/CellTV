# Testing without a console

## On a PC

`test/build_host.sh` builds CellTV as a normal Linux program with a scripted controller. FFmpeg and
Mbed TLS are needed for the PC too: build FFmpeg with the same patch and options as in
`tools/get-deps.sh`, without the cross-compile lines.

    mkdir -p build/host && cd build/host
    sh ../../test/build_host.sh celltv_host FFMPEG_PREFIX ../../deps/mbedtls gcc -fsanitize=address,undefined
    ./celltv_host wait:2 d d x wait:3 shot:picture.png

## The finished PS3 program

`sim/` runs `celltv.elf`, the real PS3 program, under `qemu-ppc64` with stand-ins for the console's system
functions: threads, memory, graphics, sound, network, controller, keyboard and the video decoder.
It does not measure speed, and it does not replace a console.

It needs `powerpc64-linux-gnu-gcc`, `qemu-ppc64-static`, and FFmpeg's h264 and mpeg2video decoders
built for big-endian powerpc64 Linux.

    sim/build.sh FFMPEG_PREFIX
    export PS3ROOT=/tmp/ps3 && mkdir -p $PS3ROOT/dev_hdd0/game/CLTV00001/USRDIR
    qemu-ppc64-static sim/sim build/ps3/celltv.elf wait:5 r x wait:3 shot:picture.png

## A provider to test with

    test/make-media.sh
    python3 test/provider.py

Then log in at `http://127.0.0.1:8099` as `viewer` with the password `p@ss w&rd`. The top of the script
lists its options, such as a small tidy list for screenshots or 75,000 films and series. Some of its
channel icons are missing, damaged, huge, slow, or on servers that do not exist.
With `--https`, `http://127.0.0.1:8099/free.m3u` is a playlist of channels as broadcasters offer them: behind
forwarding addresses, with separate sound, as DASH, or not for this country.
`test/update-server.py` stands in for GitHub to test the updater.

## Scripts

| Word | What it does |
|---|---|
| `u d l r` | Up, down, left, right |
| `x o s t` | Cross, circle, square, triangle |
| `1 2 3 4` | L1, R1, L2, R2 |
| `e` | Select |
| `wait:2.5` | Waits this many seconds |
| `text:abc` | What the on-screen keyboard will return; in the simulator, `done` then closes it |
| `shot:a.png` | Saves the screen |
| `damage:a.png` | PC only: damages a picture in 5,000 ways and lets the icon reader try them all. Use it with `-fsanitize=address,undefined` |
| `film:da.png` | Simulator only: presses a key (here `d`) and saves the next 12 screens |
