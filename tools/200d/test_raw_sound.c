/* The real raw_sound.h, with a made-up ring and clock. Writes a new MLV with headers and frames of an existing one.
 * Usage: test_raw_sound SOURCE.MLV OUTPUT.MLV [stall of the card, ms] [frames] */
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#define MIN(a,b) ((a)<(b)?(a):(b))
#define RING 0x4dec0000u
#define RSIZE 0xbb800u
static uint64_t us=4294000000ull, made, t_on; static int running; static int16_t *ring;   /* the 32 bit clock overflows during the clip */
static void run_to(uint64_t t){ if(running){ uint64_t want=(t-t_on)*48/1000; for(;made<want;made++){ uint32_t i=made%(RSIZE/4); ring[i*2]=(int16_t)made; ring[i*2+1]=(int16_t)(made>>16);} } us=t; }
static uint32_t MEM_(uint32_t a){ return a==0xd8000000u ? (running?8:0) : RING+(made*4)%RSIZE; }
#define MEM(a) MEM_(a)
#define get_us_clock() us
#define cli() 0
#define sei(x) (void)(x)
#define msleep(n) run_to(us+(n)*1000)
#define __mem_malloc(n,f,a,b) malloc(n)
#define MEM_DMA 1
#define NotifyBox(t,m) puts(m)
#define CONFIG_INT(n,v,d) int v=d
#define FIO_WriteFile(f,p,n) ((int)fwrite(p,1,n,f))
static int pre_record,rec_trigger,card_spanning; static char *raw_movie_filename="test"; static uint64_t mlv_start_timestamp;
#define use_h264_proxy() 0
#define fps_get_current_x1000() 23976
static int cam_200d=1;
#include "mlv_host.h"
static void mlv_set_type(mlv_hdr_t*h,char*t){ memcpy(h->blockType,t,4); }
static uint64_t mlv_set_timestamp(mlv_hdr_t*h,uint64_t s){ if(h) h->timestamp=us-s; return us; }
#include "raw_sound_host.h"
static int blocks;
static int write_frames(FILE**f,void*p,int n,int k,int c){ blocks++; return fwrite(p,1,n,*f)==(size_t)n; }
int main(int c,char**v){
  int stall=c>3?atoi(v[3]):0, count=c>4?atoi(v[4]):480;
  FILE*in=fopen(v[1],"rb"),*f=fopen(v[2],"wb"); static uint8_t vb[16<<20], b[1<<20]; mlv_hdr_t h; int vs=0;
  ring=calloc(1,RSIZE); running=1; t_on=us; msleep(37);
  snd_ring=RING; snd_size=RSIZE; snd_buffer=(uint8_t*)malloc(SND_HEAD+SND_CHUNK)+SND_HEAD; snd_last=snd_place(); snd_last_us=us; snd_on=snd_started=1; uint64_t made0=made;
  mlv_start_timestamp=us; mlv_file_hdr_t m;
  while(fread(&h,16,1,in)==1){ fseek(in,-16,SEEK_CUR); if(!memcmp(h.blockType,"VIDF",4)){ vs=h.blockSize; fread(vb,1,vs,in); break; }
    fread(b,1,h.blockSize,in); if(!memcmp(b,"MLVI",4)){ memcpy(&m,b,sizeof m); m.audioClass=1; memcpy(b,&m,sizeof m);} if(memcmp(b,"NULL",4)) fwrite(b,1,h.blockSize,f); }
  mlv_wavi_hdr_t w; raw_sound_fill_wavi(&w); fwrite(&w,1,sizeof w,f);
  msleep(300); uint64_t first=0;
  for(int k=0;k<count;k++){ run_to(us+41708); mlv_vidf_hdr_t*vh=(void*)vb; vh->frameNumber=k; vh->timestamp=us-mlv_start_timestamp; if(!k) first=us; raw_sound_frame(vh->timestamp);
    if(k==count/2&&stall) msleep(stall); fwrite(vb,1,vs,f); if(k%7==3||k>count-3) raw_sound_write(&f,0); }
  msleep(80); running&=1; uint64_t from=snd_from; raw_sound_finish(&f);
  fseek(f,0,0); m.videoFrameCount=count; m.audioFrameCount=raw_sound_blocks; fwrite(&m,1,sizeof m,f); fclose(f);
  printf("start of the sound: %lld, expected %lld\n",(long long)(from/4+made0),(long long)((first-41708-t_on)*48/1000));
  f=fopen(v[2],"rb"); uint32_t at=from/4+made0,bad=0,quiet=0,n=0,left=snd_taken/4; uint64_t vt=0,at0=0; 
  while(fread(&h,16,1,f)==1){ if(!memcmp(h.blockType,"VIDF",4)&&!vt) vt=h.timestamp; if(!memcmp(h.blockType,"AUDF",4)){ if(!n) at0=h.timestamp; if(h.timestamp!=at0+n*1024000ull||h.blockSize!=SND_HEAD+SND_CHUNK) puts("WRONG BLOCK"); n++;
      static int16_t s[SND_CHUNK/2]; fseek(f,SND_HEAD-16,SEEK_CUR); fread(s,1,SND_CHUNK,f); for(uint32_t i=0;i<SND_CHUNK/4;i++,at++){ if(!left){ quiet++; continue; } left--; bad+=(uint16_t)s[i*2]!=(uint16_t)at||(uint16_t)s[i*2+1]!=(uint16_t)(at>>16);} } else fseek(f,h.blockSize-16,SEEK_CUR); }
  printf("%d sound blocks, %u wrong samples, %u samples of silence at the end, first frame/sound at %llu/%llu\n",n,bad,quiet,(unsigned long long)vt,(unsigned long long)at0); return 0; }
