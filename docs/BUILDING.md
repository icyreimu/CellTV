# Building

You need Linux on x86-64 (WSL works), with git, curl, make and patch.

    tools/get-toolchain.sh
    export PS3DEV=$PWD/ps3dev PSL1GHT=$PWD/ps3dev
    export PATH=$PATH:$PS3DEV/bin:$PS3DEV/ppu/bin
    tools/get-deps.sh
    make

The result is `build/ps3/celltv.gnpdrm.pkg`. `get-toolchain.sh` downloads a ready-made toolchain from
[ps3dev](https://github.com/ps3dev/ps3dev); if you built your own, skip it and set the paths to that.
`get-deps.sh` downloads FFmpeg 4.4.5 and Mbed TLS 2.28.8 and builds FFmpeg for the console.

Notes:

- Do not use `-Wl,--gc-sections`: it removes the tables the console needs to find its system functions.
- Do not build FFmpeg with `--enable-small`: this compiler crashes on it.

## Releases and updates

CellTV looks for updates at `https://github.com/OWNER/NAME/releases/latest`. The name is built into the
program: `UPDATE_REPO` in the Makefile, or the repository itself when GitHub builds it.

To publish a version:

1. Change `APP_VERSION` in `src/celltv.h`.
2. Add a section for it at the top of `CHANGELOG.md`. Its first line is what CellTV shows to users.
3. Push that to `main`.
4. On GitHub, open **Actions > Build**, press **Run workflow** and confirm. Pushing a tag such as `v0.3.0`
   does the same.

GitHub then builds it and publishes a release with `CellTV.pkg`, `EBOOT.BIN` and `update.txt`.
`make release` makes the same three files in `build/release`.
