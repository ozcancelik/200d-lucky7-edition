# Runs the camera code for MJPEG sound and MOV files on a computer. $1: temporary folder, $2: a 1728x2048 JPEG frame
set -e; cd "$(dirname "$0")/../.."; T=$1
sed -e 's/^#include.*//' -e 's/(void \*) (snd_ring + at)/((char *) ring + at)/' -e 's/(void \*) snd_ring, bytes/(void *) ring, bytes/' modules/crop200d/sound.h > $T/sound_host.h
awk '/^\/\* --- MOV file/{p=1} /^\/\* frames that are next to each other/{p=0} p' modules/crop200d/mjpeg.h > $T/mov_host.h
cc -O1 -w -I$T -o $T/test_sound tools/200d/test_sound.c
$T/test_sound "$2" 1728 $T/sound.mov
$T/test_sound "$2" 1728 $T/sound_stall.mov 5000
