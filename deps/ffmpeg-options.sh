# common FFmpeg options: demuxers for IPTV, audio decoders, and pictures for the channel icons. Video is
# decoded by the PS3 itself.
FFCOMMON="--disable-everything --disable-programs --disable-doc --disable-avdevice --disable-avfilter --disable-swscale --disable-swresample --disable-postproc --disable-network --disable-pthreads --disable-w32threads --disable-os2threads --disable-autodetect --enable-static --disable-shared --disable-iconv --disable-debug \
--enable-demuxer=mpegts,hls,mov,matroska,aac,mp3,ac3,eac3,flv,avi,mpegps \
--enable-decoder=aac,aac_latm,mp1,mp1float,mp2,mp2float,mp3,mp3float,ac3,eac3,pcm_s16le,pcm_s16be,flac,vorbis,opus,mjpeg,webp,gif \
--enable-parser=h264,hevc,aac,aac_latm,mpegaudio,ac3,mpegvideo,opus,flac \
--enable-bsf=h264_mp4toannexb,extract_extradata,aac_adtstoasc --enable-protocol=file,crypto"
