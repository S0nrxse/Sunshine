#!/bin/sh
# Generate the deterministic high-motion workload clip: 1920x1080, 60 fps, 120 s, no audio.
#
#   gen-clip.sh OUT.mkv [SECONDS_PER_SEGMENT=30]
#
# Four 30 s segments, all from FFmpeg's synthetic sources with fixed seeds, so the same FFmpeg
# build produces the same bytes (the SHA-256 is recorded next to the clip):
#   1. scrolling detail: rule-30 cellular automaton (seeded) tinted by color bars, 4320 px tall,
#      scrolled vertically at 1200 px/s, light temporal noise
#   2. fast pans: Conway's life (seeded) on a 3840x2160 field, panned +/-960 px at 2.4 rad/s
#   3. noise over zooming fractal: mandelbrot with heavy temporal noise
#   4. mixed: rotating, zooming testsrc2 with temporal noise and a scrolling cellular automaton band
# Every segment changes every pixel every frame, so NVENC needs the full requested bitrate.
# The clip is encoded with x264 at CRF 16, capped at 60 Mbps (VBV) so the player shows full detail.
set -eu
out=$1
seg=${2:-30}
ffmpeg -hide_banner -loglevel error -y \
  -f lavfi -i "cellauto=s=1920x4320:r=60:rule=30:random_seed=5:full=1" \
  -f lavfi -i "testsrc2=s=1920x4320:r=60:d=$seg" \
  -f lavfi -i "life=s=3840x2160:r=60:mold=20:ratio=0.35:seed=7:life_color=#f0a020:death_color=#101830" \
  -f lavfi -i "mandelbrot=s=1920x1080:r=60:end_scale=0.0005:end_pts=$((seg * 60))" \
  -f lavfi -i "testsrc2=s=2400x2400:r=60:d=$seg" \
  -f lavfi -i "cellauto=s=1920x360:r=60:rule=110:random_seed=11:scroll=1" \
  -filter_complex "
    [0:v]format=gbrp[ca];[1:v]format=gbrp[bars];[ca][bars]blend=all_mode=multiply,crop=1920:1080:0:'mod(t*1200,3240)',noise=alls=14:allf=t:all_seed=101,trim=duration=$seg,setpts=PTS-STARTPTS[s1];
    [2:v]crop=1920:1080:'960+960*sin(t*2.4)':'540+540*cos(t*1.7)',scale=1920:1080:flags=neighbor,trim=duration=$seg,setpts=PTS-STARTPTS[s2];
    [3:v]noise=alls=45:allf=t+u:all_seed=202,trim=duration=$seg,setpts=PTS-STARTPTS[s3];
    [4:v]rotate=a='t*0.9':ow=1920:oh=1080,noise=alls=25:allf=t:all_seed=303,trim=duration=$seg,setpts=PTS-STARTPTS[m];
    [5:v]trim=duration=$seg,setpts=PTS-STARTPTS[band];
    [m][band]overlay=0:720[s4];
    [s1][s2][s3][s4]concat=n=4:v=1:a=0,format=yuv420p,setsar=1[v]" \
  -map "[v]" -c:v libx264 -preset medium -crf 16 -maxrate 60M -bufsize 60M -g 120 -threads 8 -x264-params "sliced-threads=0" \
  -color_primaries bt709 -color_trc bt709 -colorspace bt709 -metadata title="NOAH Bench workload" "$out"
sha256sum "$out" | tee "$out.sha256"
