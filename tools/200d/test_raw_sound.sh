# Runs the camera code for RAW video sound on a computer. $1: temporary folder, $2: any MLV clip
set -e; cd "$(dirname "$0")/../.."; T=$1
sed -e 's/^#include.*//' -e 's/(void \*) (snd_ring + at)/((char *) ring + at)/' -e 's/(void \*) snd_ring, bytes/(void *) ring, bytes/' -e 's/((void (\*)(int, int, int, int)) 0xe0530a07)(what, 0, 0, 0)/running = what/' modules/crop200d/sound.h > $T/sound_host.h
awk '/^#include "..\/..\/crop200d/{print "#include \"sound_host.h\"";p=1;next} p' modules/raw_video/mlv_lite/raw_sound.h > $T/raw_sound_host.h
python3 - "$T" <<'P'
import re,sys
s=open('modules/raw_video/mlv_rec/mlv.h').read()
out='#pragma pack(push,1)\n'
for n in ('mlv_hdr_t','mlv_file_hdr_t','mlv_vidf_hdr_t','mlv_audf_hdr_t','mlv_wavi_hdr_t'):
    out+=re.search(r'typedef struct \{[^{}]*\}\s*'+n+';',s)[0]+'\n'
open(sys.argv[1]+'/mlv_host.h','w').write(out+'#pragma pack(pop)\n')
P
cc -O1 -w -I$T -o $T/test_raw_sound tools/200d/test_raw_sound.c
$T/test_raw_sound "$2" $T/raw_sound.MLV
$T/test_raw_sound "$2" $T/raw_stall.MLV 5000 240
