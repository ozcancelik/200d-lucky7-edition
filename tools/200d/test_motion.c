/* stdin: gray frames, 1920x2280, 8 bit. Prints for every frame: motion x y, good strips, shift x y (camera code).
 * Arguments: largest shift x and y, in pixels */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include "../../modules/crop200d/motion.h"
#include "../../modules/crop200d/stabilize.h"
int main(int c,char**v){ static uint8_t g[1920*2280], f[3952*2280+64]; static struct motion_lines m[2]; struct stab_axis ax={0},ay={0}; int n=0;
 int lx=atoi(v[1])*128, ly=atoi(v[2])*128;
 while(fread(g,1,sizeof g,stdin)==sizeof g){ for(int y=0;y<2280;y++)for(int x=0;x<1920;x++){f[y*3952+56+x*2+1]=g[y*1920+x];f[y*3952+56+x*2]=0;}
  motion_read(&m[n&1],f+56,3952); if(n){struct motion r=motion_compare(&m[(n-1)&1],&m[n&1]); int sx=stab_step(&ax,r.x,lx), sy=stab_step(&ay,r.y,ly); printf("%d %d %d %d %d\n",r.x,r.y,r.good,sx,sy);} n++; } }
